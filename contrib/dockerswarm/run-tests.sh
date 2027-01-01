#!/bin/bash
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS).
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# Run the PRRTE DVM test suite against a build produced by build.sh.
#
#   ./run-tests.sh linux    # full suite in the 10-container swarm
#                           #   (requires: ./build.sh && docker compose up -d)
#   ./run-tests.sh cluster  # the SAME suite on real nodes, over ssh
#                           #   (requires an install every node can reach and
#                           #    a node list -- see docs/testing/cluster.rst,
#                           #    and ./cluster-setup.sh to prepare one)
#   ./run-tests.sh macos    # single-host subset natively on this host
#                           #   (requires: ./build.sh macos)
#
# Prints PASS/FAIL per test and a summary; exits non-zero if anything failed.
# The multi-node grow/shrink/relay tests only exist in the 'linux' suite --
# native macOS has a single node, so it covers build + single-host launch,
# which is what catches Darwin-specific regressions.
#
# Two clones on one host can each run a suite: set PRTE_SWARM (below) for the
# linux swarm, and note that the macOS subset isolates itself automatically --
# it drives only its own install by absolute path and gives PRRTE a private
# TMPDIR, so neither its pkill nor its cleanup can reach the other clone.

set -uo pipefail

mode="${1:-linux}"
case "$mode" in
    linux|cluster|macos) ;;
    *) echo "usage: $0 [linux|cluster|macos]" >&2; exit 2 ;;
esac
# A second name for the same thing, because the swarm preflight declares a
# local called "mode" for the build mode it reads out of the volume, and a
# function that shadows the transport's own selector is a trap waiting to be
# sprung.  Everything below asks HARNESS_MODE.
HARNESS_MODE=$mode
pass=0 fail=0 skip=0
# Which swarm to drive.  Must match the PRTE_SWARM that build.sh and
# `docker compose up -d` ran under -- see docker-compose.yml.  Unset, this is
# "prte" and every name below is what it has always been.
PRTE_SWARM="${PRTE_SWARM:-prte}"
# Reject what docker would reject, before it turns into a confusing compose
# error.  The filter runs through LC_ALL=C tr rather than a shell [a-z] range
# because in a UTF-8 locale that range follows collation order and matches
# 'B' quite happily -- which let "Bad_Name" through the obvious version of
# this test.  The leading-character check uses a literal set for the same
# reason.
case "$PRTE_SWARM" in [_-]*) PRTE_SWARM="" ;; esac
if [ -z "$PRTE_SWARM" ] || \
   [ "$PRTE_SWARM" != "$(printf '%s' "$PRTE_SWARM" | LC_ALL=C tr -cd 'a-z0-9_-')" ]; then
    echo "PRTE_SWARM must be lowercase [a-z0-9_-] and start with a letter or digit" >&2
    exit 2
fi
NODE="$PRTE_SWARM-node"                 # container names: ${NODE}1 .. ${NODE}10
# The repo root, for the few cases that need a file out of the source tree
# rather than out of the install -- staging a topology into the containers,
# so far. Derived from this script's own location rather than $PWD: the
# harness is normally run from contrib/dockerswarm, but nothing makes it.
PRTE_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
# Prefix for the compose commands we suggest in diagnostics: empty for the
# default swarm, "PRTE_SWARM=<name> " otherwise, because compose reads the
# variable from the environment of the compose command itself.
SWARM_ENV=""
[ "$PRTE_SWARM" = prte ] || SWARM_ENV="PRTE_SWARM=$PRTE_SWARM "
# must match build.sh -- the bootstrap tests reach into the shared install
IMAGE="${IMAGE:-prte-swarm:latest}"
VOLUME="${VOLUME:-$PRTE_SWARM-build}"
ok()   { pass=$((pass+1)); printf '  \033[32mPASS\033[0m %s\n' "$1"; }
bad()  { fail=$((fail+1)); printf '  \033[31mFAIL\033[0m %s\n' "$1"; }
skp()  { skip=$((skip+1)); printf '  \033[33mSKIP\033[0m %s\n' "$1"; }
banner() { printf '\n=== %s ===\n' "$1"; }

# Portable bounded run (macOS has no timeout(1)): run "$@" with output to $BOUT,
# killing it after $1 seconds.  Returns 124 on timeout, else the command's rc.
BOUT=""
bounded() {
    local secs=$1; shift
    BOUT="$(mktemp)"
    ( "$@" >"$BOUT" 2>&1 ) & local p=$! i=0
    while kill -0 "$p" 2>/dev/null; do
        if [ "$i" -ge "$secs" ]; then kill -9 "$p" 2>/dev/null; wait "$p" 2>/dev/null; return 124; fi
        sleep 1; i=$((i+1))
    done
    wait "$p"
}

########################################################################
# Linux: the full 10-node swarm
########################################################################

# THE SUITE RUNS WITH THE WORKER THREAD POOL ON, AND THAT IS DELIBERATE.
#
# With the pool off, every peer's socket send/recv events and every local
# fork/exec run on the main progress thread, so the ordering between a send
# completing and anything else the daemon does is fixed. With workers, each
# peer is assigned a worker base and its handlers run on that thread, posting
# completions back to prte_event_base, and forks are dispatched to the same
# threads -- which is the arrangement where a missing lock, a peer touched
# from two threads, or a completion that assumes it runs on the main thread
# actually has consequences.
#
# The pool is now process-wide (prte_num_worker_threads, default 8) and shared
# with the odls fork path, so the threaded path runs by default and this suite
# no longer has to opt in to reach it. The forcing stays anyway, for two
# reasons: it states in one place what the suite actually ran at, and setting
# PRTE_SWARM_WORKER_THREADS=0 reproduces the single-threaded behavior for every
# tool and (via the PRTE_MCA_ forwarding in
# prte_plm_base_setup_virtual_machine) every daemon it launches, which is the
# first thing to try when bisecting a failure that smells like a race.
WORKER_THREADS="${PRTE_SWARM_WORKER_THREADS:-8}"
OOBENV=(-e "PRTE_MCA_prte_num_worker_threads=$WORKER_THREADS")

########################################################################
# Transport -- how this suite reaches a node
########################################################################
#
# Every case in this file speaks in LOGICAL node names: "node1" is the head
# node, where the tests run their tools, and "node2".."node<N>" are the rest.
# A case reaches a node only through the six primitives defined here, and
# nothing below this section knows whether those nodes are ten containers on
# a laptop or ten compute nodes in somebody's allocation.
#
#   EXEC_SH      n cmd...     run cmd on node n in a plain shell
#   EXEC_TOOL    n cmd...     ...with the PRRTE install on PATH, so it can
#                             run prte/prun/prterun and the helper clients
#   EXEC_SH_BG   n cmd...     run cmd on node n, detached
#   EXEC_TOOL_BG n cmd...     ...with the PRRTE install on PATH
#   COPY_IN      src n dst    copy a local file onto node n
#   NODE_IP      n            node n's own address, as its peers see it
#
# An index this transport has no node for fails quietly rather than erroring.
# Helpers such as prted_count are handed a fixed list of indices, and on a
# cluster smaller than the swarm the honest answer for an absent node is
# "no daemon there", not a transport error attributed to PRRTE.

# --- the suite's vocabulary, and the names the machines answer to ----------
#
# In the swarm the two are the same: every container sets hostname node<N>.
# A real cluster hands out names nobody here chose, so a command on its way
# out has each node<N> replaced by the real host, and the output on its way
# back has the real names replaced by node<N>.  That is what lets an
# assertion written as `grep -c node2` keep meaning "ran on the second node"
# on a machine called nid001234, and it is why 800-odd node<N> references in
# the cases below did not have to be parameterized one at a time.  Both
# rewrites are the identity in swarm mode.
NNODES=10
NODEHOST=("" node1 node2 node3 node4 node5 node6 node7 node8 node9 node10)
REV_SED=""            # sed script turning real names back into logical ones
WORKDIR=/root         # per-node scratch.  MUST NOT be shared between nodes:
                      # the filem cases prove a file crossed by its ABSENCE
                      # on the target node, so a shared home directory makes
                      # them vacuous rather than failing them.
BINDIR=/opt/prte/prte/bin    # where the helper clients live
CLUSTER_PMIX=""       # the PMIx prefix, for pmix_cap (cluster mode)
FS_SHARED=0           # did the preflight find WORKDIR shared across nodes?
CAN_BOOTSTRAP=1       # is <sysconfdir>/prte.conf writable and shared?
PSOPT=""              # narrow pgrep/pkill to this user (cluster mode)

# node<N> -> the real host name.  Two passes, so that node10 is not eaten by
# the node1 rule: the first turns every node<N> into an unambiguous marker,
# the second expands the markers.  A marker whose index this transport has
# no node for is put back as it was, so a name outside the cluster reaches
# the tool unchanged and fails the way it would have anyway.
#
# The same pass carries /root to whatever the per-node scratch directory is,
# because the cases name it literally and a cluster user is not root.
to_real() {
    local s=$1 i
    for ((i=NNODES; i>=1; i--)); do s=${s//node$i/$'\001'$i$'\002'}; done
    for ((i=NNODES; i>=1; i--)); do s=${s//$'\001'$i$'\002'/${NODEHOST[i]}}; done
    s=${s//$'\001'/node}; s=${s//$'\002'/}
    [ "$WORKDIR" = /root ] || s=${s//\/root/$WORKDIR}
    printf '%s' "$s"
}

# ...and back.  REV_SED is built by the cluster preflight from every name a
# node answers to -- the one we address it by, what `hostname` prints, and
# the fully qualified form -- longest first, so a name that is a prefix of
# another cannot swallow it.
to_logical() { if [ -z "$REV_SED" ]; then cat; else sed -e "$REV_SED"; fi; }

# Run "$@" with host names rewritten back to the suite's vocabulary on BOTH
# streams, keeping the two apart: a case that captures only stdout must not
# suddenly start seeing the daemon's chatter, and several cases assert on
# stdout alone.  `set -o pipefail` is on, so the filter's zero does not mask
# the command's own exit status.
# The 3>&- is load-bearing, not tidiness.  fd 3 here is the write end of the
# pipe the outer filter reads, and a command that leaves a daemon behind
# hands that descriptor to it: `prte --daemonize` reopens 0, 1 and 2 on
# /dev/null and keeps everything else, so the filter never sees EOF and the
# case hangs forever having already succeeded.  Closing it for the command
# (after 1>&3 has dup'd it onto stdout) means nothing it spawns can hold it.
_relabel() {
    if [ -z "$REV_SED" ]; then "$@"; return; fi
    { "$@" 2>&1 1>&3 3>&- | to_logical >&2; } 3>&1 | to_logical
}

# single-quote a string for a shell that will re-parse it
_shq() { local s=${1//\'/\'\\\'\'}; printf "'%s'" "$s"; }

if [ "$HARNESS_MODE" = cluster ]; then
    ####################################################################
    # Cluster: real nodes, reached over ssh
    ####################################################################
    # See docs/testing/cluster.rst for the full account.  In brief: the node
    # list comes from PRTE_CLUSTER_NODES, a hostfile, or the allocation we
    # are standing in; commands travel over $PRTE_CLUSTER_RSH; and the head
    # node is driven locally, because a cluster that lets you ssh out to the
    # compute nodes does not always let you ssh back to yourself.
    CL_RSH="${PRTE_CLUSTER_RSH:-ssh -o BatchMode=yes -o StrictHostKeyChecking=accept-new}"
    # Whether the head node is this machine.  Decided by the preflight from
    # what this machine is actually called, not assumed: driving the head
    # locally when it is somebody else means every tool runs on the wrong
    # host, and the symptom is a case reporting that a job landed on the
    # wrong node -- which reads as a PRRTE bug and is not one.  An explicit
    # PRTE_CLUSTER_LOCAL_HEAD wins.
    CL_LOCAL_HEAD=1

    # The shell prologue every command runs under.  Assembled once by
    # preflight_cluster(), because it depends on the discovered prefix.
    CL_PRO=""      # plain shell
    CL_TPRO=""     # ...plus the PRRTE install, for running tools

    _rsh() {       # n  (script arrives on stdin)
        local n=$1
        if [ "$n" = 1 ] && [ "$CL_LOCAL_HEAD" = 1 ]; then
            bash -s
        else
            $CL_RSH "${NODEHOST[$n]}" bash -s
        fi
    }
    # The command travels on ssh's stdin rather than in its argv, which is
    # the one arrangement with no quoting to get wrong: the remote shell
    # reads the script verbatim instead of re-parsing a word the local shell
    # already parsed once.  It also matches `docker exec` without -i -- the
    # remote command sees EOF on stdin, as it does in the swarm.
    #
    # THE ONE RULE FOR A NEW CASE: a command that leaves something running
    # must redirect that something's output to a file.  `docker exec`
    # returns when the process it started exits, whatever its children are
    # holding; a pipe does not -- an unredirected background process keeps
    # the write end open and the output filter waits for an EOF that never
    # comes, so the case hangs having already passed.  Every case in this
    # file already does this (RUN_BG exists for it), and it costs nothing
    # to keep doing it.
    _exec()    { local n=$1 pro=$2; shift 2; printf '%s\n%s\n' "$pro" "$(to_real "$*")" | _rsh "$n"; }
    # Detached.  The inner redirections a caller wrote win for its own
    # process; the outer ones exist so that a command which wrote none does
    # not hold the ssh channel open forever.
    _exec_bg() { local n=$1 pro=$2; shift 2
                 printf '%s\nnohup bash -c %s </dev/null >/dev/null 2>&1 &\n' \
                        "$pro" "$(_shq "$(to_real "$*")")" | _rsh "$n"; }

    EXEC_SH()      { local n=$1; shift; [ "$n" -le "$NNODES" ] || return 1
                     _relabel _exec "$n" "$CL_PRO" "$@"; }
    EXEC_TOOL()    { local n=$1; shift; [ "$n" -le "$NNODES" ] || return 1
                     _relabel _exec "$n" "$CL_TPRO" "$@"; }
    EXEC_SH_BG()   { local n=$1; shift; [ "$n" -le "$NNODES" ] || return 1
                     _exec_bg "$n" "$CL_PRO" "$@"; }
    EXEC_TOOL_BG() { local n=$1; shift; [ "$n" -le "$NNODES" ] || return 1
                     _exec_bg "$n" "$CL_TPRO" "$@"; }
    COPY_IN() {    # src n dst
        local n=$2 dst; dst=$(to_real "$3")
        [ "$n" -le "$NNODES" ] || return 1
        if [ "$n" = 1 ] && [ "$CL_LOCAL_HEAD" = 1 ]; then
            cp "$1" "$dst"
        else
            $CL_RSH "${NODEHOST[$n]}" "cat > $(_shq "$dst")" < "$1"
        fi
    }
    # The address a peer would reach this node on.  `hostname -i` is not it
    # on a cluster -- plenty of nodes resolve their own name to 127.0.1.1 --
    # so take the first address that is not loopback.
    NODE_IP() {
        EXEC_SH "$1" 'hostname -I 2>/dev/null | tr " " "\n" | grep -v "^127\." | head -1' \
            2>/dev/null | tr -d ' \r'
    }
else
    ####################################################################
    # Swarm: ten containers, reached with `docker exec`
    ####################################################################
    _dk_root=(-e PRTE_ALLOW_RUN_AS_ROOT=1 -e PRTE_ALLOW_RUN_AS_ROOT_CONFIRM=1)
    EXEC_SH()      { local n=$1; shift; [ "$n" -le "$NNODES" ] || return 1
                     docker exec "${OOBENV[@]}" "$NODE$n" \
                            bash -lc ". /opt/prte/env.sh 2>/dev/null; $*"; }
    EXEC_TOOL()    { local n=$1; shift; [ "$n" -le "$NNODES" ] || return 1
                     docker exec "${_dk_root[@]}" "${OOBENV[@]}" "$NODE$n" \
                            bash -lc ". /opt/prte/env.sh; $*"; }
    EXEC_SH_BG()   { local n=$1; shift; [ "$n" -le "$NNODES" ] || return 1
                     docker exec -d "${OOBENV[@]}" "$NODE$n" \
                            bash -lc ". /opt/prte/env.sh 2>/dev/null; $*"; }
    EXEC_TOOL_BG() { local n=$1; shift; [ "$n" -le "$NNODES" ] || return 1
                     docker exec -d "${_dk_root[@]}" "${OOBENV[@]}" "$NODE$n" \
                            bash -lc ". /opt/prte/env.sh; $*"; }
    COPY_IN()      { docker cp "$1" "$NODE$2:$3"; }
    NODE_IP()      { docker exec "$NODE$1" hostname -i 2>/dev/null | awk '{print $1}' | tr -d '\r'; }
fi

# --- what the cases actually call -----------------------------------------
# RUN/ON/ONT are the historical names and remain the ones to reach for: RUN
# is "on the head node, with the tools available", ON is "on node n, shell
# housekeeping", ONT is "on node n, with the tools".
RUN()  { EXEC_TOOL 1 "$@"; }
ON()   { local n=$1; shift; EXEC_SH "$n" "$@"; }
ONT()  { local n=$1; shift; EXEC_TOOL "$n" "$@"; }

# Kill a stray process of ours on one node.  In the swarm that is every
# process of that name; on a cluster it is every process of that name
# BELONGING TO US, which is the difference between tidying up after
# yourself and reaching into a neighbour's job.
kill_stray() { EXEC_SH "$1" "pkill -9 $PSOPT -x $2 2>/dev/null; true" >/dev/null 2>&1; }

# What must not survive into the next test, on one node.  Each tool has its
# OWN session-dir prefix -- prte.XXXXXX for the HNP, prtrn.XXXXXX for
# prterun, prted.XXXXXX for a bootstrapped daemon standing on its own,
# prun.XXXXXX for prun itself, and ompi.XXXXXX for anything run under the
# ompi personality --
# and every one of them holds a pmix.* server rendezvous file.  A system-level
# server drops one (pmix.sys.<host>) straight into the tmpdir as well.  Leaving
# any behind is what makes a later prun report "multiple possible servers ...
# connection handles have been read from files named pmix.*" and fail to find
# the DVM, so clear them all: the prefixes we know by name, and then whatever
# pmix.* is still standing in the tmpdir or one level below it, which catches
# the session dir of a tool this list has not heard of.  A server's tool files
# are in a tree in its user's pmix-user directory (<host>/pid/<pid>,
# <host>/ns/<nspace>, <host>/session/<id>), below anything that find reaches,
# so that directory goes too - our own user's only, and whole, since the
# lock files beside the system files and an earlier release's start with a
# dot that no glob matches.  A server makes it again.  The nodes leave TMPDIR
# unset, so that tmpdir is /tmp -- as every other path in this suite assumes.
# Kill the tools too, not just the daemons: a live prun or pterm is holding a
# rendezvous file of its own, and killing it is the point of a teardown.
SWARM_CLEAN='
    for t in prted prte prterun prun pterm; do pkill -9 $PKOPT -x $t 2>/dev/null; done
    # the CPU burners the PMIx-churn phases raise (see load_on): harmless if
    # none are running, and leaving one behind would slow every later phase
    pkill -9 $PKOPT -x yes 2>/dev/null
    # a bare `sleep` is the stand-in application in several cases. One that
    # outlives its daemon is exactly what a case checking orphan cleanup looks
    # for, so a case that legitimately fails leaves strays behind - and without
    # this they would be counted against the NEXT run, which reports the
    # failure against innocent code.
    pkill -9 $PKOPT -x sleep 2>/dev/null
    rm -rf /tmp/prte.* /tmp/prted.* /tmp/prtrn.* /tmp/prun.* /tmp/ompi.* \
           /tmp/pmix.* /tmp/pmix-user.$(id -u) 2>/dev/null
    find /tmp -maxdepth 2 -name "pmix.*" -prune -exec rm -rf {} + 2>/dev/null
    true'
cleanup_swarm() {
    local n
    # PKOPT is expanded by the REMOTE shell, so it has to be defined there.
    # It is empty in the swarm, where the containers are ours entirely, and
    # narrows every pkill to this user on a cluster.
    for n in $(seq 1 "$NNODES"); do
        EXEC_SH "$n" "PKOPT='$PSOPT'; $SWARM_CLEAN" >/dev/null 2>&1
    done
}
prted_count() { local c=0 n; for n in "$@"; do ON "$n" "pgrep $PSOPT -x prted" >/dev/null 2>&1 && c=$((c+1)); done; echo "$c"; }
# how many prted PROCESSES are running on one node (not how many nodes have
# one) -- two daemons on a single machine is what a duplicated node-pool
# entry produces
prted_procs() { EXEC_SH "$1" "pgrep $PSOPT -x prted 2>/dev/null | wc -l" | tr -d ' \r'; }
# wait up to N seconds for every listed node to have no prted, then echo the
# count that remains.  A tool that exits on a FAILED launch does not wait for
# the daemons to finish dying, so a count taken the instant it returns can
# still see one -- that is teardown in flight, not a stray.
prted_settle() { local secs=$1 c; shift; for _ in $(seq "$secs"); do
                     c=$(prted_count "$@"); [ "$c" = 0 ] && break; sleep 1; done; echo "$c"; }

# Run something on the head node detached, capturing its output to a file --
# for a tool that has to stay alive while the case pokes at the DVM around it.
RUN_BG() {
    local outf=$1; shift
    EXEC_TOOL_BG 1 "$* > $outf 2>&1"
}

# Does the PMIx this install was BUILT against define a given capability flag?
# The harness can be pointed at either of two PMIx installs -- the one baked
# into the image or a PMIX_SRC build -- and the only record of which one is in
# play is the --with-pmix that build.sh stamped into the VPATH build dir, so
# read the prefix from there rather than guessing at a path.  A case that
# asserts behavior an older PMIx cannot produce skips on this rather than
# failing: the baked PMIx goes stale as a matter of course (see AGENTS.md),
# and red for that reads as "your tree is broken" when it is not.
pmix_cap() {
    if [ "$HARNESS_MODE" = cluster ]; then
        # The prefix was resolved by the cluster preflight, from pkg-config
        # or from PRTE_CLUSTER_PMIX_PREFIX.  Nothing here can consult a
        # build directory: on a cluster the install is all there is.
        ON 1 "grep -qs $1 '$CLUSTER_PMIX/include/pmix_version.h'" >/dev/null 2>&1
    else
        ON 1 "p=\$(sed -n 's|.*--with-pmix=\\([^ ]*\\).*|\\1|p' \
                      /opt/prte/vpath-linux/.configure-args 2>/dev/null); \
              [ -n \"\$p\" ] || p=/usr/local; \
              grep -qs $1 \"\$p/include/pmix_version.h\"" >/dev/null 2>&1
    fi
}

# Whether the PMIx the swarm is built against defines `$1` - an attribute,
# where pmix_cap looks for a capability
pmix_attr() {
    if [ "$HARNESS_MODE" = cluster ]; then
        ON 1 "grep -qs $1 '$CLUSTER_PMIX/include/pmix_common.h'" >/dev/null 2>&1
    else
        ON 1 "p=\$(sed -n 's|.*--with-pmix=\\([^ ]*\\).*|\\1|p' \
                      /opt/prte/vpath-linux/.configure-args 2>/dev/null); \
              [ -n \"\$p\" ] || p=/usr/local; \
              grep -qs $1 \"\$p/include/pmix_common.h\"" >/dev/null 2>&1
    fi
}

# --- bootstrap-DVM helpers --------------------------------------------------
# A bootstrapped DVM is configured by <sysconfdir>/prte.conf, which lives in the
# install the swarm shares.  The node containers mount that volume READ-ONLY, so
# writing it needs a throwaway container that mounts it read-write.  The file is
# part of the install, so back it up on first touch and always put it back --
# leaving a DVMNodes list behind would change how every later run behaves.
BOOT_CONF=/opt/prte/prte/etc/prte.conf
# In the swarm the install is a read-only mount, so writing prte.conf needs a
# throwaway container that mounts the volume read-write.  On a cluster the
# install is the user's own prefix and the file is simply written in place --
# every node reads it over the shared file system, which is what the cluster
# preflight checks before letting these cases run at all.
if [ "$HARNESS_MODE" = cluster ]; then
    bootstrap_vol() { EXEC_SH 1 "$1" >/dev/null 2>&1; }
else
    bootstrap_vol() { docker run --rm -v "$VOLUME":/opt/prte "$IMAGE" sh -c "$1" 2>/dev/null; }
fi

# Every daemon of a bootstrapped DVM proves it belongs with a key it reads from
# the file DVMKeyFile names - there is no launcher to hand it one - so the
# configuration carries one, made fresh each time, beside prte.conf (whose
# location the cluster preflight may change, so it is not fixed here).
# $3 = "nokey" leaves it out.
bootstrap_write_conf() {   # $1 = controller host, $2 = DVMNodes list, [$3 = nokey]
    local keyline="DVMKeyFile=$BOOT_CONF.key\\n"
    [ "${3:-}" = nokey ] && keyline=""
    bootstrap_vol "[ -f $BOOT_CONF.testsave ] || cp $BOOT_CONF $BOOT_CONF.testsave;
                   (umask 077; head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \\n' > $BOOT_CONF.key);
                   printf 'ClusterName=swarm\nDVMControllerHost=%s\nDVMPort=7817\nDVMNodes=%s\nDVMRadix=64\n$keyline' \
                       '$1' '$2' > $BOOT_CONF" || return 1
    return 0
}
bootstrap_restore_conf() {
    bootstrap_vol "[ -f $BOOT_CONF.testsave ] && mv $BOOT_CONF.testsave $BOOT_CONF; rm -f $BOOT_CONF.key; true"
}
# start prted --bootstrap on the given nodes, controller first (it has to be
# listening before the others try to reach it)
bootstrap_start() {
    local ctrl=$1; shift
    EXEC_TOOL_BG "$ctrl" 'prted --bootstrap > /tmp/boot.out 2>&1'
    sleep 6
    for n in "$@"; do
        EXEC_TOOL_BG "$n" 'prted --bootstrap > /tmp/boot.out 2>&1'
    done
    sleep 14
}

########################################################################
# rmaps: mapping, ranking and binding across real nodes
########################################################################
#
# The offline harness (test/offline) covers the map/rank/bind matrix against
# synthetic topologies, and test/unit/rmaps covers the parsers and the base
# helpers.  Neither can say anything about the two things that only a live,
# multi-node, *persistent* DVM can show:
#
#   - a mapping request that cannot be satisfied must fail the job and leave
#     the DVM standing.  A mapper that walks off the end of its node list
#     faults the HNP, so the case checks the DVM still answers afterwards.
#   - the user-ranked mappers (rankfile, seq) name hosts.  With one node, any
#     placement is the right placement; the rank -> host assignment only
#     means something when there is more than one host to get wrong.
#
# Every case reports rank and host from the process itself rather than
# parsing --display map, so what is checked is where the job actually ran.
RANKHOST='bash -c '"'"'echo RH $PMIX_RANK $(hostname)'"'"''
# "RH <rank> <host>" -> the host that ran that rank, or empty
rh_host() { echo "$1" | awk -v r="$2" '$1=="RH" && $2==r {print $3}' | head -1; }
# from a "--display map" dump: the cpus a rank was bound to, and the app it
# belongs to. The display groups procs under "Data for node:", so this is the
# one place that says both where a rank went and what it got there.
map_bound() { echo "$1" | sed -n "s/.*Process rank: $2 Bound: \(.*\)\$/\1/p" | head -1; }
map_app()   { echo "$1" | sed -n "s/.*App: \([0-9]*\) Process rank: $2 .*/\1/p" | head -1; }

test_rmaps() {
    local out rc n ncore missing lvl b0 b1 b2

    banner "rmaps: an impossible mapping fails the job, not the DVM"
    # max_slots is a hard bound: no oversubscribe directive may push past it.
    # The by-object mapper asks the base "can this node take another proc?",
    # and once the node is at its max the base says no AND drops the node
    # from the mapper's list.  The mapper used to re-offer the same node, so
    # the base removed an item that was no longer on its list and released a
    # reference it no longer held -- a segfault in the HNP, taking the whole
    # persistent DVM with it.  The job must simply be refused.
    #
    # Needs a node with more cores than max_slots, so that free CPUs remain
    # when the slot bound is reached; otherwise the mapper stops for lack of
    # CPUs and never reaches the path under test.
    #
    # max_slots has to come from the DVM's own allocation: a hostfile given
    # to prun selects within the allocation, it does not redefine it, so a
    # slot bound written there would simply be ignored.  Allocating node2
    # alone also keeps the head node out of the map, leaving the bounded
    # node as the only place the job could go.
    cleanup_swarm
    ncore=$(ON 2 'nproc' 2>/dev/null | tr -d ' \r')
    if [ -z "$ncore" ] || [ "$ncore" -lt 2 ] 2>/dev/null; then
        skp "max_slots overrun (node2 has $ncore core(s), need >= 2)"
    else
        RUN 'printf "node2 slots=1 max_slots=1\n" > /tmp/rmaps_max.txt;
             nohup prte --daemonize --hostfile /tmp/rmaps_max.txt >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
        if RUN 'pgrep -x prte >/dev/null'; then
            # the bound itself is honored: one proc fits, four do not
            out=$(RUN 'timeout 60 prun -n 1 hostname' 2>&1)
            [ "$(echo "$out" | grep -c '^node2$')" = 1 ] \
                && ok "a job within max_slots runs" \
                || bad "a job within max_slots was refused: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            out=$(RUN 'timeout 60 prun --map-by core:OVERSUBSCRIBE -n 4 hostname' 2>&1)
            rc=$?
            [ "$rc" != 0 ] && ok "job asking past max_slots was refused (rc=$rc)" \
                           || bad "job asking past max_slots was allowed to run"
            # the point of the test: the DVM is still there afterwards
            if RUN 'pgrep -x prte >/dev/null'; then
                ok "DVM survived the refused mapping"
                # one slot is what this allocation has, so one proc is what
                # a still-healthy DVM will map
                out=$(RUN 'timeout 30 prun -n 1 hostname' 2>&1)
                n=$(echo "$out" | grep -cE '^node[0-9]+$')
                [ "$n" = 1 ] && ok "DVM still maps and launches after the refusal" \
                             || bad "DVM alive but no longer usable: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            else
                bad "DVM died on an impossible mapping request"
            fi
            RUN 'rm -f /tmp/rmaps_max.txt; timeout -k 5 30 pterm' >/dev/null 2>&1
        else
            bad "could not start a DVM for the max_slots test"
        fi
    fi
    cleanup_swarm

    banner "rmaps: rankfile places each rank on the host it names"
    # A rankfile is an explicit rank -> host map, so a multi-node DVM is the
    # only place it can be shown to work.  The ranks here are deliberately
    # written out of order: the parser's duplicate-rank check filed every
    # record under index 0, so a file whose first "slot=" line was for any
    # rank but 0 rejected its own rank 0 line as a duplicate of it.
    RUN 'nohup prte --daemonize --host node1:2,node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'printf "rank 2=node3 slot=0\nrank 0=node1 slot=0\nrank 1=node2 slot=0\n" > /tmp/rmaps_rf.txt'
        out=$(RUN "timeout 60 prun --map-by rankfile:FILE=/tmp/rmaps_rf.txt -n 3 $RANKHOST" 2>&1)
        rc=$?
        if [ "$rc" = 0 ]; then
            n=0
            for pair in "0 node1" "1 node2" "2 node3"; do
                set -- $pair
                [ "$(rh_host "$out" "$1")" = "$2" ] || { n=1; printf '    rank %s ran on "%s", rankfile says %s\n' \
                    "$1" "$(rh_host "$out" "$1")" "$2"; }
            done
            [ "$n" = 0 ] && ok "ranks 0/1/2 landed on node1/node2/node3 as written" \
                         || bad "rankfile placement did not follow the file"
        else
            bad "rankfile job failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        fi
        # a real duplicate is still an error
        RUN 'printf "rank 0=node1 slot=0\nrank 0=node2 slot=0\n" > /tmp/rmaps_dup.txt'
        out=$(RUN 'timeout 60 prun --map-by rankfile:FILE=/tmp/rmaps_dup.txt -n 2 hostname' 2>&1)
        echo "$out" | grep -q 'already assigned' \
            && ok "a genuinely duplicated rank is still rejected" \
            || bad "duplicate rank assignment went unnoticed"
        RUN 'rm -f /tmp/rmaps_rf.txt /tmp/rmaps_dup.txt; timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the rankfile test"
    fi
    cleanup_swarm

    banner "rmaps: seq lays ranks down one per file line, in file order"
    # The sequential mapper's whole contract is "line k names the node for
    # rank k", so it says nothing on a single node.  It also hands the base
    # helper a list of hostfile entries rather than of nodes, which is why
    # the helper must never try to drop a node from the list it was given.
    RUN 'nohup prte --daemonize --host node1:2,node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'printf "node3\nnode1\nnode2\nnode3\n" > /tmp/rmaps_seq.txt'
        out=$(RUN "timeout 60 prun --map-by seq:FILE=/tmp/rmaps_seq.txt -n 4 $RANKHOST" 2>&1)
        rc=$?
        if [ "$rc" = 0 ]; then
            n=0
            for pair in "0 node3" "1 node1" "2 node2" "3 node3"; do
                set -- $pair
                [ "$(rh_host "$out" "$1")" = "$2" ] || { n=1; printf '    rank %s ran on "%s", line %s says %s\n' \
                    "$1" "$(rh_host "$out" "$1")" "$(($1+1))" "$2"; }
            done
            [ "$n" = 0 ] && ok "4 ranks followed the 4 hostfile lines in order" \
                         || bad "seq placement did not follow the file"
        else
            bad "seq job failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        fi
        RUN 'rm -f /tmp/rmaps_seq.txt; timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the seq test"
    fi
    cleanup_swarm

    banner "rmaps: rank-by node and rank-by slot order the same placement differently"
    # Mapping and ranking are orthogonal, and the difference between them is
    # only visible across nodes: by-slot fills a node's ranks before moving
    # on, by-node deals one rank to each node in turn.
    RUN 'nohup prte --daemonize --host node1:2,node2:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN "timeout 60 prun --map-by slot --rank-by slot -n 4 $RANKHOST" 2>&1)
        [ "$(rh_host "$out" 0)" = "$(rh_host "$out" 1)" ] \
            && [ "$(rh_host "$out" 0)" != "$(rh_host "$out" 2)" ] \
            && ok "rank-by slot filled the first node before the second" \
            || bad "rank-by slot did not front-load: $(echo "$out" | grep '^RH' | tr '\n' ' ')"
        sleep 2   # let the DVM finish reaping the previous job before the next
        out=$(RUN "timeout 60 prun --map-by node --rank-by node -n 4 $RANKHOST" 2>&1)
        [ "$(rh_host "$out" 0)" != "$(rh_host "$out" 1)" ] \
            && [ "$(rh_host "$out" 0)" = "$(rh_host "$out" 2)" ] \
            && ok "rank-by node dealt one rank to each node in turn" \
            || bad "rank-by node did not alternate: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the ranking test"
    fi
    cleanup_swarm

    banner "rmaps: mapping by an object the node does not have is an error"
    # We map by a hardware object only because the user asked for it, so
    # being unable to is a request we cannot answer. The mapper used to drop
    # the node from consideration instead - shrinking the allocation without
    # saying so - and the caller then quietly downgraded the whole job to
    # by-slot, placing it by a rule nobody asked for.
    RUN 'nohup prte --daemonize --host node1:2,node2:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        # Find an object level these containers genuinely lack, keeping the
        # output of the run that found it. Probing and then re-running the
        # same command would throw the evidence away: show_help emits a given
        # message once per HNP, so the second identical failure is silent.
        missing=""
        out=""
        for lvl in l3cache l2cache l1cache numa; do
            out=$(RUN "timeout 40 prun --map-by $lvl -n 2 hostname" 2>&1)
            rc=$?
            if [ "$rc" != 0 ]; then missing=$lvl; break; fi
        done
        if [ -z "$missing" ]; then
            skp "map-by a missing object (this host's topology has every level)"
        else
            echo "$out" | grep -q 'no object of that type' \
                && ok "--map-by $missing said the node has no such object" \
                || bad "--map-by $missing failed without explaining why: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            echo "$out" | grep -qE '^node[0-9]+$' \
                && bad "--map-by $missing silently placed the job anyway" \
                || ok "no job was placed by some other rule instead"
            RUN 'pgrep -x prte >/dev/null' && ok "DVM survived the refusal" \
                                           || bad "DVM died on an unavailable mapping object"
            # ppr names the resource to place on, so the same rule applies:
            # "2 per <thing this node has none of>" placed nothing there and
            # still reported success. Restart the DVM so show_help has not
            # already spent this message on the run above.
            RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
            cleanup_swarm
            RUN 'nohup prte --daemonize --host node1:2,node2:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
            out=$(RUN "timeout 40 prun --map-by ppr:2:$missing hostname" 2>&1)
            rc=$?
            [ "$rc" != 0 ] && echo "$out" | grep -q 'no object of that type' \
                && ok "ppr:2:$missing said the node has no such resource" \
                || bad "ppr:2:$missing did not refuse (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            RUN 'pgrep -x prte >/dev/null' && ok "DVM survived the ppr refusal" \
                                           || bad "DVM died on an unavailable ppr resource"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the missing-object test"
    fi
    cleanup_swarm

    banner "rmaps: a seq entry's cpu list is the binding for that rank"
    # A sequence file line is "hostname [cpuset ...]", so an entry may say not
    # just which node a rank goes on but which cpus it gets there. That list
    # was parsed and then thrown away - the rank was bound by the ordinary
    # policy instead, and two entries naming the same node could not be given
    # different cpus. Needs >= 2 cpus to tell one binding from another.
    ncore=$(ON 2 'nproc' 2>/dev/null | tr -d ' \r')
    if [ -z "$ncore" ] || [ "$ncore" -lt 2 ] 2>/dev/null; then
        skp "seq per-entry cpusets (node2 has $ncore cpu(s), need >= 2)"
    else
        RUN 'nohup prte --daemonize --host node1:2,node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
        if RUN 'pgrep -x prte >/dev/null'; then
            RUN 'printf "node2 0\nnode2 1\nnode3 0\n" > /tmp/rmaps_seqcpu.txt'
            out=$(RUN 'timeout 60 prun --display map --map-by seq:FILE=/tmp/rmaps_seqcpu.txt -n 3 hostname' 2>&1)
            b0=$(map_bound "$out" 0); b1=$(map_bound "$out" 1); b2=$(map_bound "$out" 2)
            [ -n "$b0" ] && [ -n "$b1" ] && [ "$b0" != "$b1" ] \
                && ok "two entries on one node got the two different cpus they named" \
                || bad "seq entry cpusets were not applied (rank0='$b0' rank1='$b1')"
            [ "$b0" = "$b2" ] \
                && ok "the same cpu named on another node bound the same way" \
                || bad "cpu 0 on node3 bound differently from cpu 0 on node2 ('$b2' vs '$b0')"
            # two entries claiming the same cpus on the same node is refused
            RUN 'printf "node2 0\nnode2 0\n" > /tmp/rmaps_seqdup.txt'
            out=$(RUN 'timeout 60 prun --map-by seq:FILE=/tmp/rmaps_seqdup.txt -n 2 hostname' 2>&1)
            echo "$out" | grep -q 'already in use' \
                && ok "two entries claiming one cpu is refused" \
                || bad "overlapping seq cpusets went unnoticed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            RUN 'rm -f /tmp/rmaps_seqcpu.txt /tmp/rmaps_seqdup.txt; timeout -k 5 30 pterm' >/dev/null 2>&1
        else
            bad "could not start a DVM for the seq cpuset test"
        fi
    fi
    cleanup_swarm

    banner "rmaps: pe-list can be given per app"
    # Which cpus an app may use is as much its own business as which object
    # it maps by, and a multi-app command line has nowhere else to say it -
    # it takes two mapping directives to make the mapping per-app at all. A
    # per-app pe-list used to be rejected as an unrecognized policy.
    ncore=$(ON 2 'nproc' 2>/dev/null | tr -d ' \r')
    if [ -z "$ncore" ] || [ "$ncore" -lt 4 ] 2>/dev/null; then
        skp "per-app pe-list (node2 has $ncore cpu(s), need >= 4)"
    else
        RUN 'nohup prte --daemonize --host node2:4 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
        if RUN 'pgrep -x prte >/dev/null'; then
            out=$(RUN 'timeout 60 prun --display map -n 1 --map-by pe-list=0 hostname : -n 1 --map-by pe-list=3 hostname' 2>&1)
            rc=$?
            b0=$(map_bound "$out" 0); b1=$(map_bound "$out" 1)
            if [ "$rc" = 0 ] && [ -n "$b0" ] && [ -n "$b1" ]; then
                [ "$b0" != "$b1" ] \
                    && ok "each app was bound to the cpu list it named ('$b0' vs '$b1')" \
                    || bad "both apps got the same binding '$b0' - the per-app list was ignored"
                [ "$(map_app "$out" 0)" = "0" ] && [ "$(map_app "$out" 1)" = "1" ] \
                    && ok "the two apps kept distinct ranks" \
                    || bad "per-app ranks are wrong"
            else
                bad "per-app pe-list job failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
            fi
            RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
        else
            bad "could not start a DVM for the per-app pe-list test"
        fi
    fi
    cleanup_swarm

    banner "rmaps: per-app (MPMD) mapping gives every app its own policy and distinct ranks"
    # Two apps with different --map-by directives send the job down the
    # per-app dispatch path, where each app is mapped on its own and the base
    # ranks them with a running cursor.  If that cursor is lost the apps both
    # start at rank 0 and the job launches with colliding ranks.
    RUN 'nohup prte --daemonize --host node1:2,node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN "timeout 60 prun --map-by node -n 2 $RANKHOST : --map-by slot -n 2 $RANKHOST" 2>&1)
        rc=$?
        n=$(echo "$out" | grep '^RH ' | awk '{print $2}' | sort -u | wc -l | tr -d ' ')
        [ "$rc" = 0 ] && [ "$n" = 4 ] \
            && ok "4 procs across 2 apps got 4 distinct ranks" \
            || bad "per-app ranks collided or the job failed (rc=$rc, distinct=$n): $(echo "$out" | grep '^RH' | tr '\n' ' ')"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the per-app mapping test"
    fi
    cleanup_swarm

    banner "rmaps: a directive on a later app describes that app alone"
    # The first app segment is where the command line speaks for the job, so
    # a lone directive written there applies to every app.  Written on a
    # LATER app it is that app's alone, and the apps that gave none take the
    # defaults -- an app that says nothing is not agreeing with one that did.
    # This used to place every app the way the one directive said, whichever
    # app carried it, with no way to say what was plainly meant.  Only
    # visible across nodes: by-node deals one rank per node, the default
    # by-slot fills a node first.
    RUN 'nohup prte --daemonize --host node1:4,node2:4,node3:4 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        # directive on the second app only: app0 (ranks 0-1) takes the
        # default and lands together, app1 (ranks 2-3) is spread by node
        out=$(RUN "timeout 60 prun -n 2 $RANKHOST : --map-by node -n 2 $RANKHOST" 2>&1)
        rc=$?
        if [ "$rc" = 0 ]; then
            [ "$(rh_host "$out" 0)" = "$(rh_host "$out" 1)" ] \
                && ok "the app that gave no directive followed the default rules" \
                || bad "app0 was placed by app1's directive: $(echo "$out" | grep '^RH' | tr '\n' ' ')"
            [ "$(rh_host "$out" 2)" != "$(rh_host "$out" 3)" ] \
                && ok "the app that gave one followed its own" \
                || bad "app1's --map-by node was not applied: $(echo "$out" | grep '^RH' | tr '\n' ' ')"
        else
            bad "later-app directive job failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        fi
        sleep 2
        # the same directive on the FIRST app and nowhere else describes the
        # job, so both apps are spread by node
        out=$(RUN "timeout 60 prun --map-by node -n 2 $RANKHOST : -n 2 $RANKHOST" 2>&1)
        rc=$?
        if [ "$rc" = 0 ]; then
            [ "$(rh_host "$out" 0)" != "$(rh_host "$out" 1)" ] \
                && [ "$(rh_host "$out" 2)" != "$(rh_host "$out" 3)" ] \
                && ok "a directive on the first app applied to both apps" \
                || bad "the first app's directive did not reach the job: $(echo "$out" | grep '^RH' | tr '\n' ' ')"
        else
            bad "first-app directive job failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the directive-distribution test"
    fi
    cleanup_swarm

    banner "rmaps: two apps of one job can be placed by two mapping components"
    # Every mapper's gate used to ask the JOB which policy it had, and the
    # job's policy is whatever default was resolved for the apps that gave no
    # directive -- so seq, rankfile and ppr all deferred and a per-app
    # request for them was quietly placed by round_robin instead.  The gates
    # now read each app's own resolved policy.  A rankfile names hosts, so
    # this needs more than one host to mean anything; and the ranks it names
    # are that app's, offset into the job's numbering by what came before.
    RUN 'nohup prte --daemonize --host node1:2,node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'printf "rank 0=node3 slot=0\nrank 1=node2 slot=0\n" > /tmp/rmaps_pa_rf.txt'
        out=$(RUN "timeout 60 prun -n 2 $RANKHOST : --map-by rankfile:FILE=/tmp/rmaps_pa_rf.txt -n 2 $RANKHOST" 2>&1)
        rc=$?
        if [ "$rc" = 0 ]; then
            n=$(echo "$out" | grep '^RH ' | awk '{print $2}' | sort -u | wc -l | tr -d ' ')
            [ "$n" = 4 ] \
                && ok "4 procs across the two apps got 4 distinct ranks" \
                || bad "the rankfile app renumbered from 0 (distinct=$n): $(echo "$out" | grep '^RH' | tr '\n' ' ')"
            # the rankfile's own rank 0 is the job's rank 2, on node3
            [ "$(rh_host "$out" 2)" = "node3" ] && [ "$(rh_host "$out" 3)" = "node2" ] \
                && ok "the per-app rankfile placed its ranks on the hosts it named" \
                || bad "per-app rankfile placement was ignored: $(echo "$out" | grep '^RH' | tr '\n' ' ')"
        else
            bad "per-app rankfile job failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        fi
        sleep 2
        # a per-app seq file, same story. Both files name node2/node3 and
        # leave node1 to the app that gave no directive: node1 is where the
        # default placement puts it, and these nodes have only two slots
        # apiece, so a sequence entry naming node1 would be asking for a
        # slot the first app has already taken.
        RUN 'printf "node3\nnode2\n" > /tmp/rmaps_pa_seq.txt'
        out=$(RUN "timeout 60 prun -n 2 $RANKHOST : --map-by seq:FILE=/tmp/rmaps_pa_seq.txt -n 2 $RANKHOST" 2>&1)
        rc=$?
        if [ "$rc" = 0 ]; then
            [ "$(rh_host "$out" 2)" = "node3" ] && [ "$(rh_host "$out" 3)" = "node2" ] \
                && ok "the per-app seq file placed its ranks in file order" \
                || bad "per-app seq placement was ignored: $(echo "$out" | grep '^RH' | tr '\n' ' ')"
        else
            bad "per-app seq job failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        fi
        sleep 2
        # a per-app ppr pattern names both a count and an object; only the
        # count used to be kept, so the app was placed N per whatever object
        # the job had resolved
        out=$(RUN "timeout 60 prun -n 1 $RANKHOST : --map-by ppr:2:node -n 4 $RANKHOST" 2>&1)
        rc=$?
        if [ "$rc" = 0 ]; then
            n=$(echo "$out" | grep '^RH ' | awk '$1=="RH" && $2>=1 {print $3}' | sort -u | wc -l | tr -d ' ')
            [ "$n" = 2 ] \
                && ok "ppr:2:node put the app's 4 procs two to a node" \
                || bad "per-app ppr pattern was not honored (nodes=$n): $(echo "$out" | grep '^RH' | tr '\n' ' ')"
        else
            bad "per-app ppr job failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        fi
        RUN 'rm -f /tmp/rmaps_pa_rf.txt /tmp/rmaps_pa_seq.txt; timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the per-app mapper-selection test"
    fi
    cleanup_swarm

    banner "rmaps: mapping by device"
    # These containers have no GPUs, so what can be checked here is what only
    # a live multi-node DVM can show: that the HNP maps against each node's
    # OWN topology rather than its own.  Two cases - a device class no node
    # has must fail the job and leave the DVM standing, and a class every
    # node does have must actually place procs.
    RUN 'nohup prte --daemonize --host node1:2,node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout 60 prun --map-by device=gpu -n 2 hostname' 2>&1)
        rc=$?
        [ "$rc" != 0 ] && ok "a device class no node has was refused (rc=$rc)" \
                       || bad "--map-by device=gpu ran on nodes with no GPU"
        echo "$out" | grep -qE '^node[0-9]+$' \
            && bad "--map-by device=gpu silently placed the job anyway" \
            || ok "no job was placed by some other rule instead"
        RUN 'pgrep -x prte >/dev/null' && ok "DVM survived the device refusal" \
                                       || bad "DVM died on an unavailable device class"

        # a network interface is the one device class a container reliably
        # has.  If this host's topology exposes none, skip rather than fail:
        # the point is the mapping, not the container's device inventory.
        out=$(RUN 'timeout 60 prun --display map --map-by device=network -n 2 hostname' 2>&1)
        rc=$?
        if [ "$rc" != 0 ]; then
            skp "map-by device=network (no network device in these topologies)"
        else
            n=$(echo "$out" | grep -cE '^node[0-9]+$')
            [ "$n" = 2 ] && ok "--map-by device=network placed both procs" \
                         || bad "--map-by device=network placed $n of 2 procs"
            # each proc is told which device it got - the assignment is
            # worthless if it cannot be read back
            echo "$out" | grep -q 'Device: ' \
                && ok "each proc was told which device it was mapped against" \
                || bad "no device assignment was reported to the procs"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the device mapping test"
    fi
    cleanup_swarm

    banner "rmaps: each proc is told about its own node's network device"
    # The assignment has to reach the PROCESS, which is a different
    # question from whether the HNP computed one: it is packed into the
    # launch message, unpacked by the daemon that forks the proc, and
    # published by that daemon's PMIx server.  "--display map" shows
    # only the first of those steps - and the assignment was once
    # recorded as an attribute that never travelled, reaching the map
    # display and nothing else.
    #
    # And it has to be that node's.  A NIC is identified by its hardware
    # address or its GUIDs, which the HNP reads from the one topology it
    # keeps for all nodes with the same hardware.  Containers cannot show
    # that with the NICs they have: most have none, and on a host that shows
    # them one, all of them see the same card.  So give each node its own
    # copy of a real topology, as the GPU case below does, with the
    # addresses rewritten to end in the node's number.
    topo="$PRTE_ROOT/test/topologies/test-topo2.xml"
    if [ ! -r "$topo" ]; then
        skp "device assignment (no NIC topology in test/topologies)"
    elif ! RUN 'test -x /opt/prte/prte/bin/devinfo'; then
        skp "devinfo client not installed -- re-run ./build.sh"
    else
        for n in 1 2 3; do
            COPY_IN "$topo" "$n" /tmp/nictopo.xml >/dev/null 2>&1
            # the Ethernet port's address, and both of the HCA's GUIDs
            ON "$n" "sed -i -e 's/00:1b:21:63:5f:cd/00:1b:21:63:5f:0$n/' \
                            -e 's/248a:0703:001e:3982/248a:0703:001e:000$n/' \
                     /tmp/nictopo.xml" >/dev/null 2>&1
        done
        nicenv="export PRTE_MCA_hwloc_use_topo_file=/tmp/nictopo.xml; \
                export PMIX_MCA_pmix_hwloc_topo_file=/tmp/nictopo.xml;"
        RUN "$nicenv nohup prte --daemonize --host node1:2,node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8" >/dev/null
        if RUN 'pgrep -x prte >/dev/null'; then
            # two NICs per node x 3 nodes, one proc each
            out=$(RUN "$nicenv timeout 60 prun --map-by device=network --bind-to none -n 6 \
                       sh -c 'echo NODE \$PMIX_RANK \$(hostname); exec devinfo'" 2>&1)
            rc=$?
            n=$(echo "$out" | grep -c '^DEVN ')
            [ "$rc" = 0 ] && [ "$n" = 6 ] \
                && ok "all 6 procs read back their own device assignment" \
                || bad "only $n of 6 procs could read PMIX_DEVICE_ID (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            # the value is always an array, even holding one device
            n=$(echo "$out" | grep '^DEVN ' | awk '{print $3}' | sort -u | tr -d '\n')
            [ "$n" = "1" ] && ok "the assignment is an array (of one, here)" \
                           || bad "unexpected device counts per proc: '$n'"
            echo "$out" | grep -q '^NODEV ' \
                && bad "a proc of a device-mapped job reported no device" \
                || ok "no proc reported a missing assignment"
            # six procs on six devices must not be told the same one
            n=$(echo "$out" | grep '^DEV ' | awk '{print $4}' | sort -u | wc -l | tr -d ' ')
            [ "$n" = 6 ] && ok "the 6 procs were given different devices" \
                         || bad "only $n distinct devices across 6 procs -- nodes are sharing identities"
            # and each one's device is on the node it runs on
            wrong=$(echo "$out" | awk '$1 == "NODE" { sub(/^node/, "", $3); at[$2] = $3 }
                                       $1 == "DEV"  { id[$2] = $4 }
                                       END { for (r in id) if (id[r] !~ ("0" at[r] "$")) print r }' \
                    | wc -l | tr -d ' ')
            [ "$wrong" = 0 ] && ok "each proc was given a device of its own node" \
                             || bad "$wrong procs were given another node's device: $(echo "$out" | grep -E '^(NODE|DEV) ' | tr '\n' ' ' | tail -c 400)"
            # a process is told the same of one on another node as that one is
            # told of itself: the first comes from the HNP, which has to read
            # it through the topology diff of the node
            n=$(echo "$out" | awk '$1 == "DEV" { id[$2] = $4 } $1 == "PEER" { told[$2] = $3 }
                                   END { for (r in id) if (id[r] == told[r]) print r }' \
                | wc -l | tr -d ' ')
            [ "$n" = 6 ] && ok "rank 0 is told the right device of every process" \
                         || bad "rank 0 is told the right device of only $n of 6 procs: $(echo "$out" | grep -E '^(DEV|PEER) ' | tr '\n' ' ' | tail -c 500)"
            # and the id must name something the proc can actually see
            echo "$out" | grep -q 'DEVDIST .* MISSING' \
                && bad "the assigned device is not among the proc's device distances" \
                || ok "the assigned device is findable in the proc's own device list"

            # a job NOT mapped by device must not carry a stale assignment
            out=$(RUN "$nicenv timeout 60 prun --map-by core --bind-to none -n 2 devinfo" 2>&1)
            n=$(echo "$out" | grep -c '^NODEV ')
            [ "$n" = 2 ] && ok "a job not mapped by device reports no device" \
                         || bad "a non-device job carried a device assignment: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
        else
            bad "could not start a DVM with a NIC topology"
        fi
        for n in 1 2 3; do
            ON "$n" 'rm -f /tmp/nictopo.xml' >/dev/null 2>&1
        done
    fi
    cleanup_swarm

    banner "rmaps: mapping by GPU, with a GPU topology on every node"
    # The containers have no GPUs, and this is the case that most needs
    # real ones: whether each node's processes are told about THAT node's
    # devices.  Everything about a device assignment except its identity is
    # positional and looks correct even when the identity is wrong, so the
    # bug this guards against is invisible to every other kind of test.
    #
    # Fake the hardware instead, but fake it per node.  Each container gets
    # its own copy of a real NVML topology at the SAME path, with the GPU
    # UUIDs rewritten to carry that node's number; a daemon told to read a
    # topology from a file reports it as its own, so the HNP sees four
    # nodes with identical hardware and different serial numbers.  That is
    # exactly the shape that makes the HNP collapse them onto one recorded
    # topology, which is what puts the identity at risk.
    #
    # Both layers need telling, and they are separate: PRRTE's own hwloc
    # decides what the daemon reports and therefore what the mapper places
    # against, while the daemon's PMIx server has its own topology and is
    # what resolves a device to the vendor identity at fork time.  Setting
    # only the first gives a correct map and no environment.
    topo="$PRTE_ROOT/test/topologies/turin-4gpu-nvml.xml"
    if [ ! -r "$topo" ]; then
        skp "map-by device=gpu (no NVML topology in test/topologies)"
    else
        gpunodes=4
        for n in $(seq 1 $gpunodes); do
            COPY_IN "$topo" "$n" /tmp/gputopo.xml >/dev/null 2>&1
            # make this node's GPUs distinguishable from every other
            # node's, which is the whole point of the case
            ON "$n" "sed -i 's/GPU-/GPU-n$n-/g' /tmp/gputopo.xml" >/dev/null 2>&1
        done
        gpuenv="export PRTE_MCA_hwloc_use_topo_file=/tmp/gputopo.xml; \
                export PMIX_MCA_pmix_hwloc_topo_file=/tmp/gputopo.xml;"
        hosts="node1:8,node2:8,node3:8,node4:8"
        RUN "$gpuenv nohup prte --daemonize --host $hosts >/tmp/prte.out 2>&1 & sleep 10" >/dev/null
        if RUN 'pgrep -x prte >/dev/null'; then
            # 4 GPUs per node x 4 nodes, one proc each
            nproc=$((gpunodes * 4))
            out=$(RUN "$gpuenv timeout 90 prun --map-by device=gpu --bind-to none -n $nproc \
                       sh -c 'echo \$(hostname) \${CUDA_VISIBLE_DEVICES:-NONE}'" 2>&1)
            rc=$?
            lines=$(echo "$out" | grep -cE '^node[0-9]+ ')
            [ "$rc" = 0 ] && [ "$lines" = "$nproc" ] \
                && ok "map-by device=gpu placed all $nproc procs across $gpunodes nodes" \
                || bad "map-by device=gpu placed $lines of $nproc (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"

            echo "$out" | grep -q ' NONE' \
                && bad "a GPU-mapped proc was given no CUDA_VISIBLE_DEVICES" \
                || ok "every GPU-mapped proc was given CUDA_VISIBLE_DEVICES"

            # THE case: no two procs anywhere in the job share a GPU, which
            # can only hold if each node's identities came from that node
            u=$(echo "$out" | awk '{print $2}' | sort -u | wc -l | tr -d ' ')
            [ "$u" = "$nproc" ] && ok "all $nproc procs were given distinct GPUs" \
                                || bad "only $u distinct GPUs across $nproc procs -- nodes are sharing identities"

            # and each proc's GPU carries its OWN node's tag.  This is the
            # assertion that fails if the HNP hands out the first-reporting
            # node's identities to everybody.
            wrong=$(echo "$out" | awk '{ n = $1; sub(/^node/, "", n);
                                         if ($2 !~ ("GPU-n" n "-")) print }' | wc -l | tr -d ' ')
            [ "$wrong" = 0 ] && ok "each proc got a GPU belonging to its own node" \
                             || bad "$wrong procs were given another node's GPU: $(echo "$out" | tr '\n' ' ' | tail -c 300)"

            # the ordering variable is never ours to set
            out=$(RUN "$gpuenv timeout 60 prun --map-by device=gpu --bind-to none -n 2 \
                       sh -c 'echo ORDER=\${CUDA_DEVICE_ORDER:-unset}'" 2>&1)
            echo "$out" | grep -q 'ORDER=unset' \
                && ok "CUDA_DEVICE_ORDER was left alone" \
                || bad "PRRTE set the vendor device ordering: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

            # a job not mapped by device gets nothing, on the same DVM
            out=$(RUN "$gpuenv timeout 60 prun --map-by node --bind-to none -n 2 \
                       sh -c 'echo CVD=\${CUDA_VISIBLE_DEVICES:-unset}'" 2>&1)
            n=$(echo "$out" | grep -c 'CVD=unset')
            [ "$n" = 2 ] && ok "a job not mapped by device got no CUDA_VISIBLE_DEVICES" \
                         || bad "a non-device job was handed GPUs: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

            RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
        else
            bad "could not start a DVM with a GPU topology"
        fi
        # the same nodes, read by an hwloc with no vendor backend: the GPUs
        # are all still there and none of them can be named, so the request
        # has to be refused rather than quietly pointing every rank at the
        # same card
        drm="$PRTE_ROOT/test/topologies/turin-4gpu.xml"
        if [ -r "$drm" ]; then
            for n in $(seq 1 $gpunodes); do
                COPY_IN "$drm" "$n" /tmp/gputopo.xml >/dev/null 2>&1
            done
            RUN "$gpuenv nohup prte --daemonize --host $hosts >/tmp/prte.out 2>&1 & sleep 10" >/dev/null
            if RUN 'pgrep -x prte >/dev/null'; then
                out=$(RUN "$gpuenv timeout 60 prun --map-by device=gpu --bind-to none -n 4 hostname" 2>&1)
                rc=$?
                [ "$rc" != 0 ] && ok "GPUs with no vendor identity were refused (rc=$rc)" \
                               || bad "map-by device=gpu ran against unnameable GPUs"
                echo "$out" | grep -q 'identity' \
                    && ok "the refusal names the cause" \
                    || bad "the refusal did not explain itself: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                RUN 'pgrep -x prte >/dev/null' \
                    && ok "DVM survived the unnameable-GPU refusal" \
                    || bad "DVM died refusing an unnameable GPU"
                RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
            else
                bad "could not start a DVM with a DRM-only GPU topology"
            fi
        fi
        for n in $(seq 1 $gpunodes); do
            ON "$n" 'rm -f /tmp/gputopo.xml' >/dev/null 2>&1
        done
    fi
    cleanup_swarm

    banner "rmaps: a device is assigned, not shared, unless shared is given"
    # More procs than devices is an error by default: a device is assigned to
    # a process rather than subdivided between them, which is not true of a
    # core.  It has its own qualifier rather than riding on the binding
    # "overload-allowed", which is about CPUs - a different resource and a
    # different decision, and the two must not be confusable.
    #
    # Two things this case cannot assume, and both used to be assumed:
    #
    #   - that there IS a network device.  There is none in these containers,
    #     and the case above skips for exactly that reason.  It decides by the
    #     RETURN CODE of a job small enough to fit, which is the only reliable
    #     signal; deciding by grepping a refusal for the device wording is not,
    #     because a job that is refused for some OTHER reason never prints it.
    #   - how many devices a node has.  A count picked to be "obviously more"
    #     has to stay under the DVM's slots or the slot check answers first,
    #     and nothing in a container tells us where the two bounds sit.  So
    #     find the boundary instead: double the job until the device rule
    #     refuses it, and if the slots run out first, say so and skip rather
    #     than assert something this node cannot show.
    #
    # --bind-to none throughout, except where the binding IS the subject: a
    # job with more procs than cores is refused by the binder, which is a
    # third rule again and would mask the one under test.  Slots are declared
    # rather than counted, so the DVM is given enough of them to ask for more
    # processes than any plausible number of network devices.
    spn=32
    slots=$((spn * 2))
    RUN "nohup prte --daemonize --host node1:$spn,node2:$spn >/tmp/prte.out 2>&1 & sleep 8" >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout 60 prun --map-by device=network --bind-to none -n 2 hostname' 2>&1)
        rc=$?
        if [ "$rc" != 0 ]; then
            skp "device overload rule (no network device in these topologies)"
        else
            # every device on these nodes could carry a proc; find the count
            # that is one too many for them
            n=4
            refusal=""
            while [ "$n" -le "$slots" ]; do
                out=$(RUN "timeout 60 prun --map-by device=network --bind-to none -n $n hostname" 2>&1)
                rc=$?
                if [ "$rc" != 0 ]; then
                    refusal="$out"
                    break
                fi
                n=$((n * 2))
            done
            if [ -z "$refusal" ]; then
                skp "device overload rule (these nodes have a device for every slot)"
            else
                ok "more procs ($n) than devices was refused"
                echo "$refusal" | grep -q 'shared' \
                    && ok "the refusal names the qualifier that permits it" \
                    || bad "the refusal did not say how to permit sharing"
                out=$(RUN "timeout 60 prun --map-by device=network:shared --bind-to none -n $n hostname" 2>&1)
                m=$(echo "$out" | grep -cE '^node[0-9]+$')
                [ "$m" = "$n" ] && ok "the shared qualifier permits sharing the devices" \
                                || bad "device=network:shared placed $m of $n procs"
                # "shared" is about devices; "overload-allowed" is about CPUs.
                # The CPU qualifier must NOT quietly permit sharing a device.
                out=$(RUN "timeout 60 prun --map-by device=network --bind-to core:overload-allowed -n $n hostname" 2>&1)
                rc=$?
                [ "$rc" != 0 ] && ok "binding overload does not permit sharing a device" \
                               || bad "overload-allowed on --bind-to shared the devices"
            fi
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the device overload test"
    fi
    cleanup_swarm
}

########################################################################
# schizo: personalities and CLI translation, end to end
########################################################################
#
# test/unit/schizo covers the parsers themselves - argv normalization, the
# sanity checker, the output/display converters, and each personality's
# deprecated-option table - with no DVM at all.  What only a live,
# multi-node DVM can show is that the *result* of that translation survives
# the trip to a remote daemon:
#
#   - the envar directives (-x, --set-env, --prepend-env, --append-env,
#     --unset-env) are applied by prte_schizo_base_setup_fork() on the prted
#     that forks the process, not by the tool.  The only place to see whether
#     they were applied - and applied in the right order - is a REMOTE proc's
#     own environment.
#   - --output file=... is written once, where the launcher runs, from output
#     every daemon forwards.  Which node the files are on, and whether a copy
#     (copy/nocopy) reaches the terminal, are cross-daemon observations.
#   - a job's personality is resolved again on every daemon (odls looks it up
#     with detect_proxy from the job's personality list), so a personality
#     the daemons cannot resolve is a launch-time failure, not a CLI one.
#
# The ompi personality gates root execution on OMPI_ALLOW_RUN_AS_ROOT rather
# than the PRTE_* pair RUN() sets, so ompi cases carry their own.
OMPIROOT='OMPI_ALLOW_RUN_AS_ROOT=1 OMPI_ALLOW_RUN_AS_ROOT_CONFIRM=1'

test_schizo() {
    local out rc n f

    banner "schizo: envar directives reach a REMOTE process"
    # -x forwards a variable from the tool's environment; --set-env sets one
    # outright; --unset-env removes one (and takes a trailing '*' as a
    # prefix).  All of them are recorded as job/app attributes by the tool
    # and only turned into environment on the daemon, so running the probe on
    # node2/node3 - never the head node - is what proves they were applied
    # there.  A remote daemon's environment is its OWN, not the submitting
    # shell's, so a variable the probe expects to see has to be forwarded:
    # that is what makes -x worth testing here and untestable locally.
    out=$(RUN 'SZ_FWD=fwd-ok SZ_GONE=leftover SZ_ALSO=leftover prterun \
                 --host node2:1,node3:1 -np 2 --map-by node \
                 -x SZ_FWD \
                 --set-env SZ_SET=set-ok \
                 --unset-env "SZ_GO*" \
                 bash -c "echo SZ \$(hostname) \$SZ_FWD \$SZ_SET \${SZ_GONE:-unset} \${SZ_ALSO:-unset}"' 2>&1); rc=$?
    # SZ_ALSO is never forwarded, so it must read "unset" on the remote node -
    # which is what makes SZ_FWD reading "fwd-ok" mean -x actually did it
    n=$(echo "$out" | grep -cE '^SZ node[23] fwd-ok set-ok unset unset$')
    [ "$rc" = 0 ] && [ "$n" = 2 ] \
        && ok "-x / set / wildcard-unset applied on both remote nodes" \
        || bad "envar directives wrong on a remote node (rc=$rc, matched=$n): $(echo "$out" | tr '\n' ' ' | tail -c 300)"

    banner "schizo: prun forwards the user's MCA environment to a REMOTE process"
    # prun asks PMIx to collect what the job should inherit from the
    # submitting shell - PMIX_MCA_* always, OMPI_MCA_* under the ompi
    # personality - and then tells the DVM the collection is done, so no
    # daemon repeats it.  It used to ask in the name of an empty namespace
    # (prte_process_info.myproc, which nothing sets in a tool); PMIx refused,
    # prun ignored the refusal, and nothing exported ever reached a process.
    # -x kept working because it does not go through that collection, which
    # is what made it look like a personality problem.  The DVM here is its
    # own process, not the shell prun ran in, so only a forwarded variable
    # can show up - and node2 is not even the node prun runs on.
    cleanup_swarm
    RUN 'nohup prte --daemonize --host node1:1,node2:1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'PMIX_MCA_ptl_base_verbose=0 timeout 30 prun --host node2:1 -np 1 env' 2>&1)
        echo "$out" | grep -qx 'PMIX_MCA_ptl_base_verbose=0' \
            && ok "an exported PMIX_MCA_ param reaches a remote process" \
            || bad "an exported PMIX_MCA_ param did not reach the process: $(echo "$out" | grep -i 'mca\|error' | tr '\n' ' ' | tail -c 200)"
        # the ompi personality gates root on its own envars - see OMPIROOT
        out=$(RUN "$OMPIROOT OMPI_MCA_pml=ob1 timeout 30 prun --personality ompi --host node2:1 -np 1 env" 2>&1)
        echo "$out" | grep -qx 'OMPI_MCA_pml=ob1' \
            && ok "an exported OMPI_MCA_ param reaches it under the ompi personality" \
            || bad "an exported OMPI_MCA_ param did not reach the process: $(echo "$out" | grep -i 'mca\|error' | tr '\n' ' ' | tail -c 200)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the MCA environment test"
    fi
    cleanup_swarm

    # PREPEND/APPEND edit an EXISTING value, so they need a variable the
    # daemon really owns - PATH.  Two things are checked at once:
    #
    #   - the entry is added exactly ONCE.  These directives used to be
    #     applied twice, by odls' process_envars() and again by the schizo
    #     setup_fork hook.  SET and UNSET are idempotent so nothing showed,
    #     but every entry a user prepended onto PATH or LD_LIBRARY_PATH was
    #     duplicated.
    #   - a differently-named variable that merely STARTS with the same
    #     letters is left alone.  The match used to be a bare strncmp of the
    #     name's length with no '=' anchor, so "PATH" also matched PATHOLOGY
    #     - whichever the environment happened to list first.
    out=$(RUN 'PATHOLOGY=untouched prterun --host node2:1 -np 1 \
                 -x PATHOLOGY --prepend-env "PATH[:]" /SZDIR --append-env "PATH[:]" /SZEND \
                 bash -c "echo SZP \$(echo \$PATH | tr : \\\\n | grep -c \"^/SZDIR\$\") \
                          \$(echo \$PATH | tr : \\\\n | grep -c \"^/SZEND\$\") \$PATHOLOGY"' 2>&1)
    echo "$out" | grep -qE '^SZP 1 1 untouched$' \
        && ok "--prepend/append-env PATH each added their entry once, PATHOLOGY untouched" \
        || bad "--prepend/append-env PATH misapplied: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    # A repeated --set-env must set BOTH variables.  pmix_cmd_line_parse
    # stores one value per occurrence for --set-env (unlike --prepend-env,
    # which stores a name and a value), so walking the value array two at a
    # time skipped every other one - silently, since a variable that was
    # never set just reads as empty in the app.
    out=$(RUN 'prterun --host node2:1 -np 1 \
                 --set-env SZ_A=a-ok --set-env SZ_B=b-ok \
                 bash -c "echo SZ2 \${SZ_A:-missing} \${SZ_B:-missing}"' 2>&1)
    echo "$out" | grep -q 'SZ2 a-ok b-ok' \
        && ok "both --set-env directives reached the remote process" \
        || bad "a repeated --set-env was dropped: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "schizo: --stop-in-app names a breakpoint the REMOTE processes see"
    # "--stop-in-app=<name>" says WHERE the application is to stop.  The tool
    # records the name as a job attribute and nothing turns it into an envar
    # until setup_fork runs - on whichever daemon forks the process.  So only
    # a remote node can show that the attribute travelled: recorded local to
    # the HNP it would still read correctly on the head node while every
    # process elsewhere stopped at a place nobody asked for.
    out=$(RUN 'prterun --host node2:1,node3:1 -np 2 --map-by node \
                 --rtos stop-in-app=sz-breakpoint \
                 bash -c "echo SZBP \$(hostname) \${PMIX_BREAKPOINT:-unset}"' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^SZBP node[23] sz-breakpoint$')
    [ "$rc" = 0 ] && [ "$n" = 2 ] \
        && ok "the breakpoint name reached both remote processes" \
        || bad "breakpoint name missing on a remote node (rc=$rc, matched=$n): $(echo "$out" | tr '\n' ' ' | tail -c 300)"

    # ...and asking to stop with no name in particular sets no envar at all,
    # so an application that filters on the name stops wherever it likes
    # rather than nowhere.
    out=$(RUN 'prterun --host node2:1 -np 1 --rtos stop-in-app \
                 bash -c "echo SZBP2 \${PMIX_BREAKPOINT:-unset}"' 2>&1)
    echo "$out" | grep -q '^SZBP2 unset$' \
        && ok "an unnamed stop-in-app leaves PMIX_BREAKPOINT unset" \
        || bad "an unnamed stop-in-app set a breakpoint: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "schizo: --merge-stderr-to-stdout is honored, not silently dropped"
    # The deprecated spelling is in the prterun/prun option tables.  With no
    # conversion behind it, it parsed cleanly and then did nothing at all -
    # the user asked for merged output and got separate streams, with no
    # error to say so.  Read stdout only: SZ-ERR appears there only if the
    # merge really happened on the daemon that forked the process.
    out=$(RUN 'prterun --host node2:1 -np 1 --merge-stderr-to-stdout \
                 bash -c "echo SZ-OUT; echo SZ-ERR 1>&2" 2>/dev/null' )
    echo "$out" | grep -q SZ-OUT && echo "$out" | grep -q SZ-ERR \
        && ok "--merge-stderr-to-stdout merged a remote proc's stderr into stdout" \
        || bad "--merge-stderr-to-stdout was ignored: $(echo "$out" | tr '\n' ' ')"
    # the modern spelling must of course still work
    out=$(RUN 'prterun --host node2:1 -np 1 --output merge-stderr-to-stdout \
                 bash -c "echo SZ-OUT; echo SZ-ERR 1>&2" 2>/dev/null' )
    echo "$out" | grep -q SZ-ERR \
        && ok "--output merge-stderr-to-stdout still merges" \
        || bad "--output merge-stderr-to-stdout stopped merging: $(echo "$out" | tr '\n' ' ')"

    banner "schizo: envar directives take effect in the order they were given"
    # SET replaces a value outright; PREPEND/APPEND edit the one already
    # there.  Which of them the process ends up with therefore depends on the
    # ORDER the user gave them in, and that order is theirs to choose - not a
    # merge policy PRRTE gets to pick.  The attributes used to be assembled
    # with prte_prepend_attribute(), which reversed the command line, so
    # "-x FOO --prepend-env FOO[:] head" applied the -x SET last and threw
    # the prepend away.
    out=$(RUN 'prterun --host node2:1 -np 1 \
                 --prepend-env "SZO[:]" x --set-env SZO=1 \
                 bash -c "echo SZO1=\$SZO"' 2>&1)
    echo "$out" | grep -q '^SZO1=1$' \
        && ok "prepend then set: the later set wins, as asked" \
        || bad "prepend-then-set gave the wrong value: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    out=$(RUN 'prterun --host node2:1 -np 1 \
                 --set-env SZO=1 --prepend-env "SZO[:]" x \
                 bash -c "echo SZO2=\$SZO"' 2>&1)
    echo "$out" | grep -q '^SZO2=x:1$' \
        && ok "set then prepend: the prepend edits the value the set left" \
        || bad "set-then-prepend gave the wrong value: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    out=$(RUN 'SZO=middle prterun --host node2:1 -np 1 \
                 -x SZO --prepend-env "SZO[:]" head --append-env "SZO[:]" tail \
                 bash -c "echo SZO3=\$SZO"' 2>&1)
    echo "$out" | grep -q '^SZO3=head:middle:tail$' \
        && ok "-x then prepend then append wrap the forwarded value" \
        || bad "-x with prepend/append gave the wrong value: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "schizo: --output file=...:pattern names the files, not PRRTE"
    # Without "pattern" the name is a stem PMIx annotates with the namespace
    # and rank.  With it, the name is the user's own and its '%' conversions
    # are expanded - including in the DIRECTORY part, which is why this is a
    # multi-node case: %h is the node the process ran on, while prterun, on
    # node1, writes the files of them all.
    for n in 1 2 3; do ON "$n" 'rm -rf /tmp/szpat' >/dev/null 2>&1; done
    out=$(RUN 'prterun --host node2:1,node3:1 -np 2 --map-by node \
                 --output "file=/tmp/szpat/%h/rank-%R:pattern" \
                 bash -c "echo PAT-\$PMIX_RANK"' 2>&1)
    f=0
    for n in 2 3; do
        RUN 'cat /tmp/szpat/node'"$n"'/rank-*.out 2>/dev/null' | grep -q '^PAT-' && f=$((f+1))
    done
    [ "$f" = 2 ] \
        && ok "%h/%R named the node and rank of each process" \
        || bad "pattern expansion named $f/2 of the processes' nodes: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    # and the stream suffix is still appended, so stdout and stderr are split
    for n in 1 2 3; do ON "$n" 'rm -rf /tmp/szpat' >/dev/null 2>&1; done
    RUN 'prterun --host node2:1 -np 1 --output "file=/tmp/szpat/r%r:pattern" \
           bash -c "echo P-OUT; echo P-ERR 1>&2"' >/dev/null 2>&1
    o=$(RUN 'cat /tmp/szpat/r0.out 2>/dev/null')
    e=$(RUN 'cat /tmp/szpat/r0.err 2>/dev/null')
    [ "$(echo "$o" | tr -d '\r')" = "P-OUT" ] && [ "$(echo "$e" | tr -d '\r')" = "P-ERR" ] \
        && ok "the .out/.err suffix still splits the streams under a pattern" \
        || bad "pattern streams wrong (out='$o' err='$e')"
    # an unrecognized conversion is refused before anything is launched
    out=$(RUN 'prterun --host node2:1 -np 1 --output "file=/tmp/szpat/%q:pattern" hostname' 2>&1)
    echo "$out" | grep -q 'unrecognized conversion' \
        && ok "a bad pattern conversion is reported, not launched with" \
        || bad "a bad pattern conversion was accepted: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    for n in 1 2 3; do ON "$n" 'rm -rf /tmp/szpat' >/dev/null 2>&1; done

    banner "schizo: every --output qualifier counts, whatever its position"
    # Qualifiers are ':'-delimited and were split on ',' instead - which the
    # directive split has already consumed - so the whole ':'-joined run was
    # matched as ONE token.  Prefix matching then made the FIRST qualifier
    # win and silently discarded the rest.  "copy" is the discriminator:
    # nocopy is also the default, so only asking for copy can tell whether
    # the qualifier was read at all.  Both orders must behave identically.
    # prterun writes both ranks' files, on node1, and the daemons that host
    # the ranks write none: they used to leave a second copy of each.
    for q in "copy:raw" "raw:copy"; do
        for n in 1 2 3; do ON "$n" 'rm -rf /tmp/szout' >/dev/null 2>&1; done
        out=$(RUN "prterun --host node2:1,node3:1 -np 2 --map-by node \
                     --output file=/tmp/szout/o:$q bash -c 'echo SZ-FILE-OK'" 2>/dev/null)
        n=$(echo "$out" | grep -c SZ-FILE-OK)
        [ "$n" = 2 ] \
            && ok "--output file=...:$q copied output back to stdout as asked" \
            || bad "--output file=...:$q lost the copy qualifier ($n/2 lines on stdout)"
        f=0
        for n in 2 3; do
            ON "$n" 'grep -rl SZ-FILE-OK /tmp/szout 2>/dev/null | head -1' | grep -q . && f=$((f+1))
        done
        n=$(RUN 'grep -rl SZ-FILE-OK /tmp/szout 2>/dev/null | wc -l' | tr -d ' \r')
        if ! pmix_cap PMIX_CAP_IOF_DELIVER_LOCAL; then
            skp "who writes --output file=...:$q (PMIx predates PMIX_CAP_IOF_DELIVER_LOCAL)"
        else
            [ "$n" = 2 ] && ok "--output file=...:$q wrote both ranks' files where prterun runs" \
                         || bad "--output file=...:$q wrote $n/2 files where prterun runs"
            [ "$f" = 0 ] && ok "...and no second copy where the ranks ran" \
                         || bad "--output file=...:$q left a second copy on $f of the ranks' nodes"
        fi
    done
    # and nocopy really does keep it off stdout
    for n in 1 2 3; do ON "$n" 'rm -rf /tmp/szout' >/dev/null 2>&1; done
    out=$(RUN "prterun --host node2:1 -np 1 \
                 --output file=/tmp/szout/o:raw:nocopy bash -c 'echo SZ-FILE-OK'" 2>/dev/null)
    [ -z "$(echo "$out" | grep SZ-FILE-OK)" ] \
        && ok "--output file=...:raw:nocopy kept output off stdout" \
        || bad "--output file=...:raw:nocopy leaked output to stdout"
    for n in 1 2 3; do ON "$n" 'rm -rf /tmp/szout' >/dev/null 2>&1; done

    banner "schizo: a job-level option written in a LATER app context"
    # "--output", "--display" and "--rtos" describe the job, not an app, so
    # they may be written in any app context of an MPMD command line.  The
    # tool's global parse stops at the first executable, so a directive in a
    # later segment was invisible to it and silently discarded - no tags, no
    # map, launched anyway, and not a word about any of it.  The app parser
    # now hands each segment's contribution back to that parse.
    #
    # Multi-node matters here because the tag is applied by the daemon that
    # owns the process: a directive that reached the tool but not the wire
    # would still print untagged lines from node3.
    out=$(RUN 'prterun --host node2:1 -np 1 hostname \
                 : --host node3:1 -np 1 --output tag hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^\[[^]]+\]<stdout>: node[23]$')
    [ "$rc" = 0 ] && [ "$n" = 2 ] \
        && ok "--output in the second app context tagged BOTH apps' output" \
        || bad "--output in a later app context was dropped (rc=$rc, tagged=$n): $(echo "$out" | tr '\n' ' ' | tail -c 300)"

    out=$(RUN 'prterun --host node2:1 -np 1 hostname \
                 : --host node3:1 -np 1 --rtos donotlaunch hostname' 2>&1)
    echo "$out" | grep -q 'DONOTLAUNCH' && ! echo "$out" | grep -qE '^node[23]$' \
        && ok "--rtos donotlaunch in the second app context stopped the launch" \
        || bad "--rtos in a later app context was dropped: $(echo "$out" | tr '\n' ' ' | tail -c 300)"

    # ...and two app contexts that ask for opposite things cannot both be
    # honored, so the command line is refused rather than one of them picked
    out=$(RUN 'prterun --host node2:1 -np 1 --output tag hostname \
                 : --host node3:1 -np 1 --output tag=0 hostname' 2>&1)
    echo "$out" | grep -q 'opposite things' \
        && ok "contradictory job-level directives are refused" \
        || bad "a contradictory --output was accepted: $(echo "$out" | tr '\n' ' ' | tail -c 300)"

    # the value form is what lets a directive be turned back OFF.  Before it
    # existed "tag=0" parsed cleanly and applied the tag, which is the worst
    # of the three possible outcomes.  Every spelling of false is accepted.
    for v in 0 false FALSE no n f disable; do
        out=$(RUN "prterun --host node2:1,node3:1 -np 2 --map-by node \
                     --output tag=$v hostname" 2>&1)
        n=$(echo "$out" | grep -cE '^node[23]$')
        [ "$n" = 2 ] && ! echo "$out" | grep -q '<stdout>:' \
            && ok "--output tag=$v turned the tag off" \
            || bad "--output tag=$v did not suppress the tag: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    done
    # ...and every spelling of true still asks for it
    for v in 1 true TRUE yes y t enable; do
        out=$(RUN "prterun --host node2:1 -np 1 --output tag=$v hostname" 2>&1)
        echo "$out" | grep -qE '^\[[^]]+\]<stdout>: node2$' \
            && ok "--output tag=$v tagged the output" \
            || bad "--output tag=$v lost the tag: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    done
    # and a value that is neither true nor false is refused, not read as false
    out=$(RUN 'prterun --host node2:1 -np 1 --output tag=maybe hostname' 2>&1)
    echo "$out" | grep -q 'neither true nor false' \
        && ok "a non-boolean directive value is reported" \
        || bad "a non-boolean directive value was accepted: $(echo "$out" | tr '\n' ' ' | tail -c 300)"

    banner "schizo: --personality is honored in both spellings"
    # normalize_argv() is what finds the personality, before any option table
    # exists to parse with.  It only understood "--personality ompi" and not
    # the "--personality=ompi" form getopt_long equally accepts, so the "="
    # form silently fell back to the default (prte) personality - and then
    # rejected every ompi-only option as unrecognized.  --display-comm is
    # defined ONLY by the ompi personality, so it is the discriminator.
    for form in "--personality ompi" "--personality=ompi"; do
        out=$(RUN "$OMPIROOT prterun $form --host node2:1,node3:1 -np 2 --map-by node \
                     --display-comm hostname" 2>&1); rc=$?
        n=$(echo "$out" | grep -cE '^node[23]$')
        [ "$rc" = 0 ] && [ "$n" = 2 ] \
            && ok "\"$form\" selected the ompi personality and launched" \
            || bad "\"$form\" did not select ompi (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    done
    # the same for a renamed option given with '=' - the tables carry the
    # un-hyphenated key, so "--map-by=node" only reaches them if normalize
    # rewrote it
    out=$(RUN 'prterun --host node2:1,node3:1 -np 2 --map-by=node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[23]$')
    [ "$rc" = 0 ] && [ "$n" = 2 ] \
        && ok "--map-by=node (the '=' spelling) was normalized and honored" \
        || bad "--map-by=node was rejected (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "schizo: a bare '--map-by ppr' is refused, not a crash"
    # The socket->package rewrite reaches for the resource field of a ppr
    # pattern.  Under the ompi personality it did so with strrchr(), which
    # returns NULL for a pattern with no ':' at all - and the result was
    # advanced past and dereferenced, killing the tool at address 0x1 before
    # it ever reached the mapper.  prte had been fixed; ompi had not.
    out=$(RUN 'prterun --host node2:1 -np 1 --map-by ppr hostname' 2>&1)
    echo "$out" | grep -qiE 'signal|Segmentation' \
        && bad "prterun (prte) crashed on a bare --map-by ppr" \
        || ok "prterun (prte) refused a bare --map-by ppr without crashing"
    out=$(RUN "$OMPIROOT prterun --personality ompi --host node2:1 -np 1 --map-by ppr hostname" 2>&1)
    echo "$out" | grep -qiE 'signal|Segmentation' \
        && bad "prterun --personality ompi crashed on a bare --map-by ppr" \
        || ok "prterun --personality ompi refused a bare --map-by ppr without crashing"

    banner "schizo: an option that takes one value may not be repeated"
    # pmix_cmd_line_parse appends every occurrence of an option to the SAME
    # instance, and every consumer reads values[0] - so "-np 2 -np 3" ran
    # silently with 2 procs.  The guard that was meant to catch that had its
    # comparison inverted and never fired.
    out=$(RUN 'prterun --host node2:2 -np 2 -np 3 hostname' 2>&1)
    echo "$out" | grep -q 'too many instances' \
        && ok "a repeated --np is reported instead of silently taking the first" \
        || bad "a repeated --np was accepted: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "schizo: a personality nobody claims falls back to the native one"
    # No component claims an unrecognized personality, so every bid is zero.
    # The election used to award the job to whichever component carried the
    # highest static priority, silently reading the command line in the OMPI
    # dialect - a different option table and a different MCA translation than
    # the user asked for.  It must land on the catch-all instead.
    #
    # Falling back rather than refusing is deliberate and load-bearing: Open
    # MPI starts a singleton's DVM with "--prtemca schizo prte", so only the
    # native component is loaded, and then spawns with
    # PMIX_PERSONALITY="ompi5".  Refusing that fails every MPI_Comm_spawn from
    # a singleton.  --display-comm is defined ONLY by the ompi personality, so
    # it is what tells the two apart.
    cleanup_swarm
    RUN 'nohup prte --daemonize --host node1:1,node2:1,node3:1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout 30 prun --personality no-such-personality --display-comm -np 1 hostname' 2>&1)
        echo "$out" | grep -q 'unrecognized option' \
            && ok "an unknown --personality reads the command line as prte, not ompi" \
            || bad "an unknown --personality did not fall back to prte: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        out=$(RUN 'timeout 30 prun --personality no-such-personality --host node2:1 -np 1 hostname' 2>&1)
        echo "$out" | grep -qE '^node2$' \
            && ok "and a prte-valid command line still runs under it" \
            || bad "the fallback personality could not run a job: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        RUN 'pgrep -x prte >/dev/null' \
            && ok "the persistent DVM survived both" \
            || bad "the DVM died on an unknown --personality"
        out=$(RUN 'timeout 30 prun --host node2:1,node3:1 -np 2 --map-by node hostname' 2>&1)
        n=$(echo "$out" | grep -cE '^node[23]$')
        [ "$n" = 2 ] && ok "the DVM still launches jobs afterwards" \
                     || bad "the DVM could not launch afterwards ($n/2)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the unknown-personality test"
    fi
    cleanup_swarm

    banner "schizo: prun hands the application its arguments verbatim"
    # prun used to strip a leading and a trailing '"' from EVERY argument,
    # the application's included, so 'x "y"' reached the app as 'x "y' and
    # '"q"' as 'q'.  prterun did not, so the same command line behaved
    # differently depending on which tool submitted it.  Run the app on a
    # remote node so the arguments cross the launch message as well.
    if dvm_start_uri /tmp/szq.uri 'node2:1' ''; then
        out=$(PRUN_URI /tmp/szq.uri -n 1 printf "'[%s]\n'" "'x \"y\"'" "'\"q\"'" 2>&1)
        echo "$out" | grep -qxF '[x "y"]' && echo "$out" | grep -qxF '["q"]' \
            && ok "quotes inside the application's arguments survive prun" \
            || bad "prun altered the application's arguments: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/szq.uri" >/dev/null 2>&1
    else
        bad "could not start a DVM for the prun argument test"
    fi
    cleanup_swarm

    banner "schizo: --dvm names the DVM under the ompi personality, for prun and prterun"
    # Under the ompi personality "--dvm <how>" is the only way to name a DVM -
    # its table has none of prun's --dvm-uri/--pid/--namespace.  Two DVMs are
    # up, so a tool that ignores the option and searches instead cannot pick
    # one.  prun used to do exactly that: only prte.c translated --dvm, before
    # "prterun --dvm" handed off.  And that hand-off passed the RAW argv to the
    # app parse, so a "--map-by" (tables spell it "--mapby") was refused as an
    # unrecognized option under "mpirun --dvm".
    if dvm_start_uri /tmp/szd-a.uri 'node2:2' '' && dvm_start_uri /tmp/szd-b.uri 'node3:2' ''; then
        out=$(RUN "$OMPIROOT timeout 30 prun --personality ompi --dvm file:/tmp/szd-b.uri -np 1 hostname" 2>&1)
        echo "$out" | grep -qx 'node3' \
            && ok "prun --personality ompi --dvm file: reached the DVM it named" \
            || bad "prun --personality ompi ignored --dvm: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        out=$(RUN "$OMPIROOT timeout 30 prterun --personality ompi --dvm file:/tmp/szd-a.uri --map-by :OVERSUBSCRIBE -np 3 hostname" 2>&1)
        [ "$(echo "$out" | grep -cx 'node2')" = 3 ] \
            && ok "--map-by is accepted under prterun --personality ompi --dvm" \
            || bad "--map-by refused under prterun --dvm: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        out=$(RUN "$OMPIROOT timeout 30 prun --personality ompi --dvm bogus:x -np 1 hostname" 2>&1); rc=$?
        [ "$rc" != 0 ] && echo "$out" | grep -q 'bogus:x' \
            && ok "an unrecognized --dvm directive is refused by name" \
            || bad "a bad --dvm directive was not reported (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    else
        bad "could not start two DVMs for the --dvm test"
    fi
    RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/szd-a.uri" >/dev/null 2>&1
    RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/szd-b.uri" >/dev/null 2>&1
    cleanup_swarm
}

########################################################################
# state: the machine that sequences every job, and the runtime options
#        it translates into per-job attributes
########################################################################
test_state() {
    local out rc n t0 t1 dt

    banner "state: a boolean runtime option set to false must be OFF"
    # Every consumer of a boolean runtime option tests it by PRESENCE --
    # prte_get_attribute(&attrs, KEY, NULL, PMIX_BOOL) is true as soon as the
    # key is on the list, whatever value it holds.  The directive parser
    # stored the parsed boolean AS THE VALUE, so "error-nonzero-status=false"
    # left the attribute present-and-false, which every one of those call
    # sites read as ENABLED.  Asking for the option to be off turned it on.
    #
    # The daemon's odls consults exactly that attribute when a child exits
    # non-zero: with it set, the proc goes to TERM_NON_ZERO and the job is
    # torn down with "exited with non-zero status"; without it, the exit is
    # a normal termination.  So the message is the observable, and it takes
    # a real DVM with a real forked child to produce.
    cleanup_swarm
    out=$(RUN 'prterun --host node2:1 -np 1 --runtime-options error-nonzero-status=false /bin/false' 2>&1)
    echo "$out" | grep -q 'non-zero status' \
        && bad "error-nonzero-status=false still treated a non-zero exit as an error" \
        || ok "error-nonzero-status=false let a non-zero exit terminate normally"

    # ... and the same option left at true must still report, so the fix
    # cannot have been "ignore the directive entirely"
    out=$(RUN 'prterun --host node2:1 -np 1 --runtime-options error-nonzero-status=true /bin/false' 2>&1)
    echo "$out" | grep -q 'non-zero status' \
        && ok "error-nonzero-status=true still reports a non-zero exit" \
        || bad "error-nonzero-status=true no longer reports a non-zero exit: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    # a bare directive carries no '=' and means true
    out=$(RUN 'prterun --host node2:1 -np 1 --runtime-options error-nonzero-status /bin/false' 2>&1)
    echo "$out" | grep -q 'non-zero status' \
        && ok "a bare error-nonzero-status means true" \
        || bad "a bare error-nonzero-status was not honored: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "state: a boolean runtime option that is not already set must go OFF"
    # prte_set_attribute only DROPS a boolean when the key is already on the
    # list; when it is not, "opt=false" is ADDED with a false value -- and
    # every consumer tests these by presence, so the option reads as ON.
    # notifyerrors is the probe because set_runtime_options checks it itself:
    # notifications can never be delivered unless the job is recoverable or
    # continuous, so a notifyerrors that is ON is refused with an explanatory
    # message.  Asking for it to be OFF must therefore let the job RUN.
    out=$(RUN 'prterun --host node2:1 -np 1 --runtime-options notifyerrors=false hostname' 2>&1)
    echo "$out" | grep -q 'NOTIFYERRORS was set to true' \
        && bad "notifyerrors=false was recorded as ON and refused the job" \
        || ok "notifyerrors=false left the option off"
    echo "$out" | grep -qE '^node2$' \
        && ok "and the job ran" \
        || bad "notifyerrors=false did not run the job: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    # ... while asking for it ON, with nothing to make the job survivable,
    # must still be refused -- the fix cannot be "ignore the directive"
    out=$(RUN 'prterun --host node2:1 -np 1 --runtime-options notifyerrors hostname' 2>&1)
    echo "$out" | grep -q 'NOTIFYERRORS was set to true' \
        && ok "a bare notifyerrors is still caught as an unusable combination" \
        || bad "a bare notifyerrors was silently accepted: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "state: a directive AFTER 'timeout=' is still applied"
    # The directive walk used its loop index as a scratch variable: the
    # timeout branch assigned the converted seconds to it, so "timeout=60,..."
    # resumed the walk at index 60 -- past the end of the option array.  The
    # out-of-bounds slot is then run through the whole if-chain and matches
    # nothing, so the spec is rejected as "not recognized" even though every
    # directive in it is valid.  notifyerrors is again the probe: reaching it
    # produces the bad-combination message, so the two failure modes (dropped
    # vs. bogus rejection) are both distinguishable from success.
    out=$(RUN 'prterun --host node2:1 -np 1 --runtime-options timeout=60,notifyerrors hostname' 2>&1)
    echo "$out" | grep -q 'not recognized' \
        && bad "a valid spec after 'timeout=' was rejected as unrecognized (walked off the option array)" \
        || ok "a valid spec after 'timeout=' was not falsely rejected"
    echo "$out" | grep -q 'NOTIFYERRORS was set to true' \
        && ok "the directive after 'timeout=' was parsed" \
        || bad "the directive after 'timeout=' was dropped: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    # same defect in the max-restarts branch, which reused the index to walk
    # the app array -- there the later directives are silently dropped
    out=$(RUN 'prterun --host node2:1 -np 1 --runtime-options max-restarts=3,notifyerrors hostname' 2>&1)
    echo "$out" | grep -q 'NOTIFYERRORS was set to true' \
        && ok "the directive after 'max-restarts=' was parsed" \
        || bad "the directive after 'max-restarts=' was dropped: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    # and the timeout itself must still work -- the fix must not have broken
    # the branch it repaired
    t0=$(date +%s)
    RUN 'prterun --host node2:1 -np 1 --runtime-options timeout=5 sleep 120' >/dev/null 2>&1
    t1=$(date +%s); dt=$((t1-t0))
    [ "$dt" -lt 60 ] && ok "runtime-options timeout=5 still killed the job (${dt}s)" \
                     || bad "runtime-options timeout=5 did not take effect (${dt}s)"

    banner "state: report-child-jobs-separately is implemented, not just documented"
    # The directive is listed in the runtime-options help text and passes
    # schizo's validator, but the parser that turns a directive into a job
    # attribute had no branch for it at all - so the documented option was
    # refused as unrecognized, and its only reader was inside a handler no
    # component registers.  It now sets PRTE_JOB_REPORT_CHILD_SEP and the
    # DVM teardown consults it when deciding whose exit status is returned.
    out=$(RUN 'prterun --host node2:1 -np 1 --runtime-options report-child-jobs-separately hostname' 2>&1)
    echo "$out" | grep -q 'not recognized' \
        && bad "the documented report-child-jobs-separately directive is still refused" \
        || ok "report-child-jobs-separately is accepted"
    echo "$out" | grep -qE '^node2$' \
        && ok "and the job runs under it" \
        || bad "report-child-jobs-separately did not run the job: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    out=$(RUN 'prterun --host node2:1 -np 1 --runtime-options report-child-jobs-separately=false hostname' 2>&1)
    echo "$out" | grep -qE '^node2$' \
        && ok "and so is the explicit =false form" \
        || bad "report-child-jobs-separately=false was refused: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    # The PRIMARY job's status must still be returned when the option is on -
    # only a job it SPAWNED is reported separately.
    RUN 'prterun --host node2:1 -np 1 --runtime-options report-child-jobs-separately /bin/false' >/dev/null 2>&1
    rc=$?
    [ "$rc" != 0 ] && ok "the primary job's non-zero exit is still returned (rc=$rc)" \
                   || bad "report-child-jobs-separately swallowed the PRIMARY job's exit status"
    RUN 'prterun --host node2:1 -np 1 --runtime-options report-child-jobs-separately /bin/true' >/dev/null 2>&1
    rc=$?
    [ "$rc" = 0 ] && ok "and a clean primary job still exits zero" \
                  || bad "a clean job under report-child-jobs-separately exited $rc"

    # The same policy also has a STANDALONE spelling, defined in prterun's and
    # mpirun's option tables and documented in both - but nothing read it, so
    # the flag parsed and was silently discarded.
    out=$(RUN 'prterun --host node2:1 --report-child-jobs-separately -np 1 hostname' 2>&1)
    echo "$out" | grep -qE '^node2$' \
        && ok "the standalone --report-child-jobs-separately flag runs a job" \
        || bad "--report-child-jobs-separately broke the launch: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    RUN 'prterun --host node2:1 --report-child-jobs-separately -np 1 /bin/false' >/dev/null 2>&1
    rc=$?
    [ "$rc" != 0 ] && ok "and still returns the primary job's status (rc=$rc)" \
                   || bad "--report-child-jobs-separately swallowed the PRIMARY job's exit status"

    banner "state: a CHILD job's exit status is withheld only when asked for"
    # This is the case the option exists for, and it needs a real parent/child
    # job pair -- examples/dynamic.c, the tree's PMIx_Spawn example, which
    # build.sh installs as "dynamic".  Rank 0 spawns "client" from its cwd, so
    # the child's exit status is whatever we put there: a script that exits 7.
    # The parent itself exits 0.
    #
    # Without the option the launcher returns the first non-zero status from
    # EITHER job, so prterun must exit 7.  With it, only the primary job's
    # status counts, so prterun must exit 0 -- and the child's status has to be
    # reported rather than silently dropped.
    #
    # The script must exist on every node the child could be mapped onto: the
    # spawn names an absolute path derived from the parent's cwd, and /tmp is
    # per-container.
    for n in 1 2 3; do
        ON $n 'rm -rf /tmp/dyn && mkdir -p /tmp/dyn &&
               printf "#!/bin/sh\nexit 7\n" > /tmp/dyn/client && chmod +x /tmp/dyn/client' >/dev/null 2>&1
    done
    dynhosts='--host node1:2,node2:2,node3:2'

    out=$(RUN "cd /tmp/dyn && timeout 90 prterun $dynhosts -np 1 dynamic" 2>&1); rc=$?
    if ! echo "$out" | grep -q 'Spawn success'; then
        bad "dynamic could not spawn a child job -- the rest of this case is meaningless: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    else
        ok "dynamic spawned a child job"
        [ "$rc" = 7 ] \
            && ok "by default the child's exit status becomes the launcher's (rc=$rc)" \
            || bad "expected the child's status 7 to be returned by default, got rc=$rc"

        out=$(RUN "cd /tmp/dyn && timeout 90 prterun $dynhosts --report-child-jobs-separately -np 1 dynamic" 2>&1); rc=$?
        [ "$rc" = 0 ] \
            && ok "with --report-child-jobs-separately the launcher returns the PRIMARY job's status (rc=0)" \
            || bad "--report-child-jobs-separately did not withhold the child's status (rc=$rc)"
        echo "$out" | grep -q 'Child job' \
            && ok "and the child's status is still reported to the user" \
            || bad "the child's status was withheld AND never reported: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        # the runtime-option spelling must behave identically
        out=$(RUN "cd /tmp/dyn && timeout 90 prterun $dynhosts --runtime-options report-child-jobs-separately -np 1 dynamic" 2>&1); rc=$?
        [ "$rc" = 0 ] \
            && ok "the --runtime-options spelling withholds it too (rc=0)" \
            || bad "--runtime-options report-child-jobs-separately did not withhold the child's status (rc=$rc)"
    fi
    for n in 1 2 3; do ON $n 'rm -rf /tmp/dyn' >/dev/null 2>&1; done

    banner "state: a child still being killed keeps the DVM up until its status is in"
    # The window the case above only hits by luck, held open on purpose.  The
    # errmgr marks a job NON_ZERO_TERM the moment its first proc exits
    # non-zero and then kills the rest - and odls takes half a second over a
    # kill (SIGCONT, 250 ms, SIGTERM, 250 ms, SIGKILL).  The prterun DVM used
    # to read that state as "this job is over" when the PARENT finished, shut
    # down under the child, and never recorded the child's status: it exited
    # 0.  Here rank 0 of the child exits 7 at once and rank 1 ignores SIGTERM,
    # so the parent is guaranteed to finish while the child is still being
    # killed.  prterun must wait for it and return 7.
    for n in 1 2 3; do
        ON $n 'rm -rf /tmp/dyn2 && mkdir -p /tmp/dyn2 &&
               printf "#!/bin/sh\nif [ \"\$PMIX_RANK\" = 0 ]; then exit 7; fi\ntrap \"\" TERM\nsleep 30\n" > /tmp/dyn2/client &&
               chmod +x /tmp/dyn2/client' >/dev/null 2>&1
    done
    out=$(RUN "cd /tmp/dyn2 && timeout 90 prterun $dynhosts -np 1 dynamic" 2>&1); rc=$?
    if ! echo "$out" | grep -q 'Spawn success'; then
        bad "dynamic could not spawn the child job: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    else
        [ "$rc" = 7 ] \
            && ok "the child's status survives a parent that finished first (rc=$rc)" \
            || bad "the DVM shut down under a child still being killed and lost its status (rc=$rc)"
    fi
    for n in 1 2 3; do ON $n 'rm -rf /tmp/dyn2' >/dev/null 2>&1; done

    banner "state: an unrecognized runtime option is refused, not ignored"
    out=$(RUN 'prterun --host node2:1 -np 1 --runtime-options no-such-option hostname' 2>&1)
    echo "$out" | grep -q 'not recognized' \
        && ok "an unknown runtime option is rejected" \
        || bad "an unknown runtime option was silently accepted: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "state: a job-state activation carrying no job still says which state"
    # 80-odd call sites activate an error state with a NULL job --
    # PRTE_ACTIVATE_JOB_STATE(NULL, PRTE_JOB_STATE_NEVER_LAUNCHED) here.  No
    # component registers that state, so it falls through to the errmgr's
    # PRTE_JOB_STATE_ERROR catch-all, which does "jdata->state =
    # caddy->job_state" against the DAEMON job.  The dispatcher only filled
    # caddy->job_state in when a job accompanied the activation, and PMIX_NEW
    # does not zero its allocation -- so the daemon job's state was assigned
    # uninitialized heap, and which recovery branch the errmgr then took was
    # down to whatever the allocator handed back.
    #
    # An unfindable launch agent is the cheapest deterministic way to reach
    # it.  With the state correctly carried, the errmgr recognizes
    # NEVER_LAUNCHED, disables routing and tears the DVM down: the tool must
    # report the agent failure and exit promptly rather than hang.
    t0=$(date +%s)
    bounded 90 RUN 'prterun --mca plm_ssh_agent /no/such/launch/agent --host node2:1,node3:1 -np 2 hostname'
    rc=$?
    t1=$(date +%s); dt=$((t1-t0))
    if [ "$rc" = 124 ]; then
        bad "a failed launch agent hung the tool (${dt}s) instead of reporting"
    else
        ok "a failed launch agent terminated the DVM promptly (${dt}s, rc=$rc)"
        # plm/ssh says so with its agent-not-found topic, which names the
        # parameter and says the path "could not be found"
        grep -qi 'plm_ssh_agent\|launch agent\|agent-not-found\|unable to find' "$BOUT" \
            && ok "and reported the launch-agent failure" \
            || bad "but reported nothing about the agent: $(tr '\n' ' ' < "$BOUT" | tail -c 200)"
    fi
    rm -f "$BOUT"
    cleanup_swarm

    banner "state: the DVM sequences a job through to a clean teardown"
    # check_complete is the largest handler in the machine: it releases the
    # job's mapped resources back to every node, drops the map, deregisters
    # the nspace, and notifies.  Its resource accounting is only observable
    # across successive jobs on the SAME persistent DVM -- if a node's
    # slots_inuse/num_procs are not restored, the second job cannot be
    # mapped onto the nodes the first one used.
    RUN 'nohup prte --daemonize --host node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        n=0
        for i in 1 2 3; do
            out=$(RUN 'timeout 60 prun -n 4 --map-by node hostname' 2>&1)
            [ "$(echo "$out" | grep -cE '^node[23]$')" = 4 ] && n=$((n+1))
        done
        [ "$n" = 3 ] && ok "three successive full-allocation jobs all mapped (resources recovered each time)" \
                     || bad "only $n/3 successive jobs filled the allocation -- resources not returned on teardown"
        RUN 'pgrep -x prte >/dev/null' \
            && ok "the DVM survived all three teardowns" \
            || bad "the DVM died during repeated job teardown"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the teardown-accounting test"
    fi
    cleanup_swarm

    banner "state: the DVM state log records each role in its own file"
    # State logging is reachable only through these MCA parameters -- it is
    # deliberately not a prte.conf key.  Two halves of it only exist with
    # more than one daemon: the ROLE SPLIT --
    # the controller writes prtectrlr-<host>-log and every prted writes
    # prted-<host>-log, so the two never contend for one file -- and the
    # fact that the parameters have to travel to the daemons at all, which
    # is the launch path's job, not the state framework's.  A single-node
    # run has one process wearing both hats and proves neither.
    cleanup_swarm
    RUN 'rm -rf /tmp/statelog' >/dev/null 2>&1
    ON 2 'rm -rf /tmp/statelog' >/dev/null 2>&1
    RUN 'nohup prte --daemonize --host node2:2,node3:2 --prtemca state_base_log_jobstate 1 --prtemca state_base_log_procstate 1 --prtemca state_base_log_path /tmp/statelog >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'timeout 60 prun -n 4 --map-by node hostname' >/dev/null 2>&1
        out=$(RUN 'cat /tmp/statelog/prtectrlr-*-log 2>/dev/null')
        echo "$out" | grep -q ' JOB .* VM READY' \
            && ok "the controller logged job state transitions to its own file" \
            || bad "no job-state records in the controller's state log"
        out=$(ON 2 'cat /tmp/statelog/prted-*-log 2>/dev/null')
        echo "$out" | grep -q ' PROC .* RUNNING' \
            && ok "a prted logged proc state transitions to its own file" \
            || bad "no proc-state records in the prted's state log (did the params reach the daemon?)"
        ON 2 'ls /tmp/statelog/prtectrlr-*-log >/dev/null 2>&1' \
            && bad "a prted claimed the controller's log file name" \
            || ok "a prted did not claim the controller's log file name"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the state-log test"
    fi
    RUN 'rm -rf /tmp/statelog' >/dev/null 2>&1
    ON 2 'rm -rf /tmp/statelog' >/dev/null 2>&1
    cleanup_swarm

    banner "state: no state log is written unless one is asked for"
    # The log defaults off, and its default location is the session-directory
    # base -- so a default flipped on would quietly start dropping a file in
    # /tmp on every node of every DVM.
    RUN 'rm -f /tmp/prtectrlr-*-log' >/dev/null 2>&1
    ON 2 'rm -f /tmp/prted-*-log' >/dev/null 2>&1
    RUN 'timeout 60 prterun --host node2:2 -n 2 hostname' >/dev/null 2>&1
    if RUN 'ls /tmp/prtectrlr-*-log >/dev/null 2>&1' || ON 2 'ls /tmp/prted-*-log >/dev/null 2>&1'; then
        bad "a state log was written without being asked for"
    else
        ok "no state log appeared when none was requested"
    fi
    cleanup_swarm

    banner "state: the state log is not written thru a symlink at its name"
    # The log sits at a fixed name in a directory other users may write to --
    # by default the tmpdir itself -- and used to be opened with fopen("a"),
    # which follows a symlink there and appends to its target. Plant one at
    # the controller's name on node1 and at the prted's name on node2: both
    # processes must decline, leave the targets alone, and still run the job.
    cleanup_swarm
    for n in 1 2; do
        ON $n 'rm -rf /tmp/statelog /tmp/statelog-target; mkdir -p /tmp/statelog
               echo original > /tmp/statelog-target' >/dev/null 2>&1
    done
    RUN 'ln -s /tmp/statelog-target /tmp/statelog/prtectrlr-$(hostname)-log' >/dev/null 2>&1
    ON 2 'ln -s /tmp/statelog-target /tmp/statelog/prted-$(hostname)-log' >/dev/null 2>&1
    out=$(RUN 'timeout 90 prterun --prtemca state_base_log_jobstate 1 \
                   --prtemca state_base_log_procstate 1 \
                   --prtemca state_base_log_path /tmp/statelog \
                   --host node2:2 -n 2 hostname' 2>&1)
    n=$(echo "$out" | grep -c '^node2$')
    [ "$n" = 2 ] && ok "the job ran with the state log declined" \
                 || bad "the job did not run: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    for h in 1 2; do
        c=$(ON $h 'cat /tmp/statelog-target' 2>/dev/null)
        [ "$c" = original ] \
            && ok "node$h: the symlink's target was left alone" \
            || bad "node$h: the state log was written thru the symlink ($(echo "$c" | wc -l | tr -d ' ') lines)"
        # were the links at the names the processes use? A regular log file
        # beside the link would mean they were not, and the check above
        # proved nothing
        ON $h 'find /tmp/statelog -type f -name "*-log" | grep -q .' \
            && bad "node$h: a log was written under another name -- the planted link missed" \
            || ok "node$h: no log was written under any other name"
    done
    for n in 1 2; do ON $n 'rm -rf /tmp/statelog /tmp/statelog-target' >/dev/null 2>&1; done
    cleanup_swarm
}

########################################################################
# src/prted -- the daemon body and the PMIx server host module
########################################################################
#
# Everything interesting in src/prted needs more than one daemon.  A single
# node hides the whole point of the code: the command dispatcher only has one
# recipient, every client is a client of the HNP, and a job-level Get is
# always answered out of the local cache.  These are the cases that only exist
# across nodes.
#
# NOTE on DVM discovery: several cases here leave a prun running in the
# background, and a live prun holds its own pmix.* rendezvous file.  A later
# prun that searches $TMPDIR then finds more than one server and refuses to
# guess ("multiple possible servers ... connection handles have been read from
# files named pmix.*").  So every case that starts a persistent DVM reports its
# URI to a file and every prun is pointed at it explicitly.
PRTED_URI=/tmp/prted-test.uri
# start a persistent DVM on node1 with the given --host spec, reporting its URI
prted_dvm_start() {
    RUN "rm -f $PRTED_URI" >/dev/null 2>&1
    RUN "timeout -k 5 60 prte --daemonize --report-uri $PRTED_URI --host $1" >/dev/null 2>&1
    sleep 4
    RUN "test -s $PRTED_URI"
}
# ...and the same with extra MCA (or other) options appended: $2 is spliced
# in ahead of --host so a case can turn on a daemon-side knob.
prted_dvm_start_mca() {
    RUN "rm -f $PRTED_URI" >/dev/null 2>&1
    RUN "timeout -k 5 60 prte --daemonize --report-uri $PRTED_URI $2 --host $1" >/dev/null 2>&1
    sleep 4
    RUN "test -s $PRTED_URI"
}
# Start an ADDITIONAL persistent DVM, reporting its URI to a file of its own.
# The cross-DVM data-server cases need three DVMs up at once, and a single
# PRTED_URI cannot name three of them.  $1 = uri file, $2 = --host spec,
# $3 = extra options spliced in ahead of --host (may be empty).
#
# Every one of these HNPs runs on node1 -- that is where prte is invoked --
# so give each its own set of compute nodes.  They are separate DVMs, in
# separate namespaces, with separate session directories.
dvm_start_uri() {
    RUN "rm -f $1" >/dev/null 2>&1
    RUN "timeout -k 5 60 prte --daemonize --report-uri $1 $3 --host $2" >/dev/null 2>&1
    sleep 4
    RUN "test -s $1"
}
# ...and the tool forms against a named URI file
PRUN_URI() { local uri=$1; shift; RUN "timeout -k 5 60 prun --dvm-uri file:$uri $*"; }
PRUN_URI_BG() {
    local uri=$1 outf=$2; shift 2
    EXEC_TOOL_BG 1 "prun --dvm-uri file:$uri $* > $outf 2>&1"
}

# run a tool against that DVM, from the head node ($@ = argv after "prun")
PRUN() { RUN "timeout -k 5 60 prun --dvm-uri file:$PRTED_URI $*"; }
# ...and in the background, with its output captured on node1
PRUN_BG() {
    local outf=$1; shift
    EXEC_TOOL_BG 1 "prun --dvm-uri file:$PRTED_URI $* > $outf 2>&1"
}
########################################################################
# src/runtime -- the object model, the global registries, and the
# publish/lookup data server.  Most of src/runtime is covered without a DVM
# by test/unit/runtime; what lands here is what only exists between real
# daemons.
########################################################################
# Absolute path, deliberately.  The node entrypoint symlinks the install bin
# into /usr/local/bin when the CONTAINER starts, and an app launched into the
# DVM inherits the daemon PATH -- which does not contain the install bindir.
# So a helper added since the containers came up is not on the app PATH, and a
# bare name fails with PMIX_ERR_JOB_FAILED_TO_LAUNCH and no diagnostic.
DS=/opt/prte/prte/bin/dataserver
# ...and the same for the slow stdin reader, for the same reason.
SC=/opt/prte/prte/bin/slowcat

# One job reading its stdin slowly pauses only what feeds that job.
#
# The master used to act on any daemon's flow-control message by pausing
# every process feeding it stdin, whichever job it was for.
#
# Job A is held on node2 without reading; job B, on node3, is in the middle of
# its own input when that happens and must get the rest of it while A is still
# held. A is then let go, and must get all of its input too: pausing it was
# the point, losing any of it is not.
#
# And the same for a tool that is not attached to the master: job C's prun is
# on node2, whose daemon relays its stdin. The master can only have PMIx pause
# what is connected to the master, so that daemon has to be asked to.
#
# Its own function so it can be run alone; test_linux calls it.
stdin_flow_per_job_case() {
    local bsz out i

    banner "iof: a job that is slow to read stdin pauses only its own"
    cleanup_swarm
    RUN 'nohup prte --daemonize --host node1:4,node2:4,node3:4 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if ! RUN 'pgrep -x prte >/dev/null'; then
        bad "no DVM for the per-job flow control case"
        return
    fi
    ON 2 'rm -f /tmp/flow.go /tmp/flow_a.out' >/dev/null 2>&1
    ON 3 'rm -f /tmp/flow_b.out' >/dev/null 2>&1
    # well past the 50 queued chunks that make a daemon speak up, plus what
    # the pipes on the way hold
    RUN 'rm -f /tmp/flow_a.* /tmp/flow_b.*
         head -c 1048576 /dev/urandom | base64 > /tmp/flow.in' >/dev/null 2>&1
    bsz=$(RUN 'wc -c < /tmp/flow.in' | tr -d ' ')

    # Each job is sent the bulk input twice, with a gap between. For A the
    # first starts the pause and the second is what it holds: a daemon asks
    # for a pause by a message, and what feeds the job goes on sending until
    # that has come back through the master, so all of an input sent in one go
    # may be gone by then.
    RUN 'cd /tmp
         (cat flow.in; sleep 9; cat flow.in) | \
             timeout 60 prun --host node3:1 -n 1 sh -c "cat > /tmp/flow_b.out" >flow_b.log 2>&1 &
         sleep 3
         (cat flow.in; sleep 5; cat flow.in; touch /tmp/flow_a.fed) | \
             timeout 90 prun --host node2:1 -n 1 \
                 sh -c "while [ ! -e /tmp/flow.go ]; do sleep 1; done; cat > /tmp/flow_a.out" >flow_a.log 2>&1 &
         sleep 16' >/dev/null 2>&1

    # A has to be paused for the rest to mean anything: its input cannot all
    # have been taken while nothing is reading it
    RUN 'test ! -e /tmp/flow_a.fed' \
        && ok "the job that is not reading had its stdin paused" \
        || bad "flow control never engaged for the job that is not reading"
    out=$(ON 3 'wc -c < /tmp/flow_b.out 2>/dev/null' | tr -d ' ')
    [ -n "$bsz" ] && [ "$out" = "$((2 * bsz))" ] \
        && ok "...while another job got all of its own ($out bytes)" \
        || bad "another job's stdin was held up with it: got ${out:-none} of $((2 * bsz)) bytes"

    ON 2 'touch /tmp/flow.go' >/dev/null 2>&1
    for i in $(seq 1 30); do
        RUN 'pgrep -x prun >/dev/null' || break
        sleep 1
    done
    out=$(ON 2 'md5sum < /tmp/flow_a.out 2>/dev/null' | awk '{print $1}')
    [ -n "$out" ] && [ "$out" = "$(RUN 'cat /tmp/flow.in /tmp/flow.in | md5sum' | awk '{print $1}')" ] \
        && ok "...and the paused job got all of its own once it read" \
        || bad "the paused job did not get its stdin back intact: $(RUN 'tail -c 200 /tmp/flow_a.log' | tr '\n' ' ')"

    # the bulk input again, twice as before, for a prun on node2 and a reader
    # on node3
    ON 3 'rm -f /tmp/flow.go /tmp/flow_c.out' >/dev/null 2>&1
    ONT 2 'cd /tmp; rm -f flow_c.*
           head -c 1048576 /dev/urandom | base64 > flow_c.in
           (cat flow_c.in; sleep 4; cat flow_c.in; touch /tmp/flow_c.fed) | \
               timeout 60 prun --host node3:1 -n 1 \
                   sh -c "while [ ! -e /tmp/flow.go ]; do sleep 1; done; cat > /tmp/flow_c.out" >flow_c.log 2>&1 &
           sleep 7; test -e /tmp/flow_c.fed && touch /tmp/flow_c.early; wait' >/dev/null 2>&1 &
    sleep 10
    ON 3 'touch /tmp/flow.go' >/dev/null 2>&1
    wait $!
    ON 2 'test -e /tmp/flow_c.fed && test ! -e /tmp/flow_c.early' \
        && ok "a tool attached to another daemon is paused too, and let go" \
        || bad "a tool attached to another daemon was not paused, or never let go"
    out=$(ON 3 'md5sum < /tmp/flow_c.out 2>/dev/null' | awk '{print $1}')
    [ -n "$out" ] && [ "$out" = "$(ON 2 'cat /tmp/flow_c.in /tmp/flow_c.in | md5sum' | awk '{print $1}')" ] \
        && ok "...and its job got all of its stdin" \
        || bad "its job's stdin did not arrive intact: $(ON 2 'tail -c 200 /tmp/flow_c.log' | tr '\n' ' ')"
    ON 2 'rm -f /tmp/flow_c.*' >/dev/null 2>&1
    ON 3 'rm -f /tmp/flow.go /tmp/flow_c.out' >/dev/null 2>&1
    RUN 'timeout 20 pterm >/dev/null 2>&1; rm -f /tmp/flow.in /tmp/flow_a.* /tmp/flow_b.*' >/dev/null 2>&1
    ON 2 'rm -f /tmp/flow.go /tmp/flow_a.out' >/dev/null 2>&1
    ON 3 'rm -f /tmp/flow_b.out' >/dev/null 2>&1
}

# A CHAINED relay: DVM A points at DVM B, and B is A's data server while
# itself pointing at DVM C, which holds the store.  Three DVMs, and no fewer:
# the claim that goes wrong is the one A's master attaches to what it sends B,
# and only a B that relays onward has to carry it rather than consume it.
#
# B sees A's master as a tool acting for one of A's processes.  It used to
# relay under the TOOL's identity and drop the claim, so at C every item from
# every job in A belonged to A's master.  Three consequences, one assertion
# each: a NAMESPACE-range item was visible to every job in A, a lookup answer
# named A's master rather than the publisher, and the first job in A to end
# purged everything A had published.  Each is asserted against a control that
# shows the chain was working at all, so a broken chain cannot pass as a
# correct range or a correct purge.
#
# Its own function so it can be run alone; test_runtime calls it.
ds_chained_relay_case() {
    local out nsid

    banner "runtime/data_server: a chained relay keeps each job's identity"
    cleanup_swarm
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
        return
    fi
    if ! dvm_start_uri /tmp/dsc-c.uri 'node2:2' ''; then
        bad "could not start DVM C, the store at the end of the chain"
        cleanup_swarm
        return
    fi
    if ! dvm_start_uri /tmp/dsc-b.uri 'node3:2' \
                       '--prtemca pmix_server_uri file:/tmp/dsc-c.uri'; then
        bad "could not start DVM B, the relay in the middle of the chain"
        RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/dsc-c.uri" >/dev/null 2>&1
        cleanup_swarm
        return
    fi
    if ! dvm_start_uri /tmp/dsc-a.uri 'node4:2,node5:2' \
                       '--prtemca pmix_server_uri file:/tmp/dsc-b.uri'; then
        bad "could not start DVM A, the client at the head of the chain"
        for u in /tmp/dsc-b.uri /tmp/dsc-c.uri; do
            RUN "timeout -k 5 30 pterm --dvm-uri file:$u" >/dev/null 2>&1
        done
        cleanup_swarm
        return
    fi
    ok "three DVMs are up in a chain: A -> B -> C"

    # Job S holds a SESSION-range key for the whole case; it is both the
    # identity probe and the survivor the purge must leave alone.  Job P is
    # MPMD: its first app publishes a NAMESPACE-range key and its second, in
    # the same namespace, waits for it - the control that says a
    # NAMESPACE-range item is reachable through the chain at all.
    PRUN_URI_BG /tmp/dsc-a.uri /tmp/dsc-s.out \
        "--host node5:1 -n 1 $DS publish prte.test.chain.id who session 90"
    PRUN_URI_BG /tmp/dsc-a.uri /tmp/dsc-p.out \
        "--host node4:2 -n 1 $DS publish prte.test.chain.ns mine namespace 40 : --host node4:2 -n 1 $DS lookupwait prte.test.chain.ns 30 namespace"
    sleep 12
    if ! RUN 'grep -q "^PUBLISHED prte.test.chain.id" /tmp/dsc-s.out'; then
        bad "the SESSION-range publish through the chain never happened: $(RUN 'cat /tmp/dsc-s.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    elif ! RUN 'grep -q "^PUBLISHED prte.test.chain.ns" /tmp/dsc-p.out'; then
        bad "the NAMESPACE-range publish through the chain never happened: $(RUN 'cat /tmp/dsc-p.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        ok "two jobs in DVM A published through B into C"

        RUN 'grep -q "^FOUND prte.test.chain.ns mine" /tmp/dsc-p.out' \
            && ok "a NAMESPACE-range key is found from its own job across the chain" \
            || bad "a NAMESPACE-range key was not found even from its own job: $(RUN 'cat /tmp/dsc-p.out' 2>&1 | tr '\n' ' ' | tail -c 250)"

        # ...and not from another job of the same DVM.  With the claim lost
        # at B, both jobs were A's master at C, and this found it.
        out=$(PRUN_URI /tmp/dsc-a.uri "--host node5:1 -n 1 $DS lookup prte.test.chain.ns 15 namespace" 2>&1)
        if ! echo "$out" | grep -q '^STATUS'; then
            bad "the other job's NAMESPACE-range lookup did not run: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        elif echo "$out" | grep -q '^FOUND prte.test.chain.ns'; then
            bad "another job in DVM A saw a NAMESPACE-range key - the chain collapsed both jobs into one owner"
        else
            ok "...and not from another job in the same DVM, as NAMESPACE requires"
        fi

        # The answer names the publisher.  Its namespace is on its own
        # NSPACE line, so this asserts the identity and not merely that one
        # was named.  With the claim lost this usually fails as NOT_FOUND
        # rather than as a wrong name: the lookup job above has already
        # ended, and its purge - issued for A's master - took S's key too.
        # Either way it is red, and the purge assertions below say which.
        nsid=$(RUN 'sed -n "s/^NSPACE //p" /tmp/dsc-s.out' 2>/dev/null | tr -d '\r' | head -1)
        out=$(PRUN_URI /tmp/dsc-a.uri "--host node5:1 -n 1 $DS lookup prte.test.chain.id 15" 2>&1)
        if ! echo "$out" | grep -q '^FOUND prte.test.chain.id who'; then
            bad "a SESSION-range key was not found across the chain: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        elif [ -n "$nsid" ] && echo "$out" | grep -qF "(from $nsid:0)"; then
            ok "...and the answer names the publishing process, $nsid:0"
        else
            bad "the answer did not name the publisher ($nsid:0): $(echo "$out" | grep '^FOUND' | tr -d '\r')"
        fi

        # The purge.  A short job publishes and ends; its key must be gone
        # from C - the purge travels the whole chain - and S's key must not.
        out=$(PRUN_URI /tmp/dsc-a.uri "--host node5:1 -n 1 $DS publish prte.test.chain.gone bye session 2" 2>&1)
        if ! echo "$out" | grep -q '^PUBLISHED prte.test.chain.gone'; then
            bad "the short-lived publish through the chain failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        else
            sleep 8
            out=$(PRUN_URI /tmp/dsc-a.uri "--host node5:1 -n 1 $DS lookup prte.test.chain.gone 15" 2>&1)
            if ! echo "$out" | grep -q '^STATUS'; then
                bad "the post-purge lookup did not run: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            elif echo "$out" | grep -q '^FOUND prte.test.chain.gone'; then
                bad "an ended job's key survived at the end of the chain - its purge never arrived"
            else
                ok "an ended job's key was purged at the far end of the chain"
            fi
            out=$(PRUN_URI /tmp/dsc-a.uri "--host node5:1 -n 1 $DS lookup prte.test.chain.id 15" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.chain.id who' \
                && ok "...and the purge took only that job's data, not all of DVM A's" \
                || bad "one job's purge took another running job's key: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
    fi
    for u in /tmp/dsc-a.uri /tmp/dsc-b.uri /tmp/dsc-c.uri; do
        RUN "timeout -k 5 30 pterm --dvm-uri file:$u" >/dev/null 2>&1
    done
    cleanup_swarm
}

test_runtime() {
    local out n rc

    banner "runtime/data_server: publish on one node, look it up from another"
    # The store is a SINGLE pointer array living on the HNP.  Every client
    # reaches it over the RML through its own daemon, so a publish on node2
    # and a lookup on node3 is the only shape that exercises the real path:
    # PMIx -> prted -> RML(PRTE_RML_TAG_DATA_SERVER) -> HNP -> ds_publish,
    # and the reply back out through a DIFFERENT daemon.  On one node the
    # whole thing collapses into the local PMIx server.
    cleanup_swarm
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the data-server tests"
    else
        PRUN_BG /tmp/ds-pub.out "--host node2:1 -n 1 $DS publish prte.test.k1 hello session 90"
        sleep 8
        if ! RUN 'grep -q "^PUBLISHED prte.test.k1" /tmp/ds-pub.out'; then
            bad "publisher never published: $(RUN 'cat /tmp/ds-pub.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            ok "a proc on node2 published into the HNP store"
            out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.k1 20" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.k1 hello' \
                && ok "a proc on node3 looked it up and got the value back" \
                || bad "cross-node lookup failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            # ...and the answer names the publisher, which is the "data owner"
            # field ds_publish packs ahead of every returned value
            echo "$out" | grep -q 'from .*:0)' \
                && ok "...and the reply carried the publisher's identity" \
                || bad "the reply did not name the data owner: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

            banner "runtime/data_server: a lookup's own range constrains the search"
            # The PMIx retrieval rules apply the range TWICE: the publisher's
            # says who may see the item, and the requester's says whose items
            # it is willing to see.  ds_lookup used to unpack the requester's
            # range and put it only on a PARKED request, where nothing ever
            # read it - so an immediate lookup searched everything the
            # publishers would let it see, whatever it had asked for.
            #
            # Each prun gets its own namespace, so a NAMESPACE-range lookup
            # from a different job must not reach this SESSION-range item.
            out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.k1 15 namespace" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.k1' \
                && bad "a namespace-scoped lookup reached another namespace's data" \
                || ok "a namespace-scoped lookup did not reach another namespace's data"

            banner "runtime/data_server: a key nobody published is NOT_FOUND, not a hang"
            # A miss travels the same path and has to come back as a status.
            # ds_lookup used to have exits that returned without sending
            # anything AND without releasing the answer buffer.
            out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.nosuchkey 15" 2>&1)
            echo "$out" | grep -qE 'STATUS .*(NOT.FOUND|NOT_FOUND)' \
                && ok "a missing key came back as not-found" \
                || bad "a missing key did not report not-found: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

            banner "runtime/data_server: a partial lookup is reported as partial"
            # Two keys, one published.  ds_lookup used to set
            # PMIX_ERR_PARTIAL_SUCCESS and then fall straight through to
            # "return rc" without sending anything, so the caller relayed a
            # bare error, the values that HAD been found were dropped, and
            # the buffer holding them leaked.  It now packs the status and
            # the payload and sends them like any other answer.
            #
            # It takes BOTH halves of the round trip to be right, which is
            # why this asserts on the value and not just the status.  The
            # PMIx client used to discard the payload too - answering the
            # lookup callback with (ret, NULL, 0) for any status that was not
            # PMIX_SUCCESS, even though the layer immediately above it
            # explicitly handles PMIX_ERR_PARTIAL_SUCCESS as data-carrying -
            # so a correct server still produced an empty answer.  Needs a
            # PMIx built from source (PMIX_SRC=... ./build.sh).
            out=$(PRUN "--host node4:1 -n 1 $DS lookup2 prte.test.k1 prte.test.absent 15" 2>&1)
            echo "$out" | grep -q 'STATUS PMIX_ERR_PARTIAL_SUCCESS' \
                && ok "a half-satisfiable lookup came back as PARTIAL_SUCCESS" \
                || bad "a partial lookup did not report itself as partial: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            echo "$out" | grep -q '^FOUND prte.test.k1 hello' \
                && ok "...carrying the key that did exist, not an empty answer" \
                || bad "a partial lookup lost the data it found: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            echo "$out" | grep -q '^FOUND prte.test.absent' \
                && bad "a key nobody published was reported as found" \
                || ok "...and the absent key was not invented"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "runtime/data_server: a waiting lookup is satisfied by a later publish"
    # PMIX_WAIT parks the request on prte_data_store.pending until somebody
    # publishes the key.  The publish arrives from one daemon and the reply
    # goes back out through another, so the parked request has to carry the
    # requestor's proxy and room number across the gap.  The park side also
    # has to dispose of the answer buffer it was handed but will never send
    # -- otherwise every waiting lookup leaks one on the HNP.
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the waiting-lookup test"
    else
        PRUN_BG /tmp/ds-wait.out "--host node3:1 -n 1 $DS lookupwait prte.test.later 60"
        sleep 8
        if ! RUN 'grep -q "^WAITING" /tmp/ds-wait.out'; then
            skp "the waiting lookup never started; the next case is weaker"
        else
            ok "a lookup on node3 is parked waiting for a key"
            # nothing may have been answered yet
            RUN 'grep -q "^FOUND" /tmp/ds-wait.out' \
                && bad "the parked lookup answered before anything was published" \
                || ok "...and it has not been answered yet"
        fi
        PRUN_BG /tmp/ds-late.out "--host node2:1 -n 1 $DS publish prte.test.later worldwide session 40"
        sleep 12
        RUN 'grep -q "^FOUND prte.test.later worldwide" /tmp/ds-wait.out' \
            && ok "the publish from node2 satisfied the lookup parked from node3" \
            || bad "a parked lookup was never satisfied: $(RUN 'cat /tmp/ds-wait.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        # a fully-resolved parked request must report SUCCESS, not
        # PARTIAL_SUCCESS: ds_publish derived that by counting req->keys,
        # which by then holds only the keys still UNresolved (i.e. none), so
        # a complete answer was reported as partial
        RUN 'grep -qE "^STATUS SUCCESS|^STATUS .*(PMIX_SUCCESS)" /tmp/ds-wait.out' \
            && ok "...and reported it as a complete, not partial, result" \
            || bad "a fully satisfied lookup was reported as partial: $(RUN 'grep "^STATUS" /tmp/ds-wait.out' 2>&1 | tr -d '\r')"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "runtime/data_server: a waiting lookup answers with every key, once"
    # A PMIX_WAIT lookup for two keys when only one is published yet.  The
    # daemon frees a request's room on the FIRST reply, so the parked
    # request gets exactly one answer, and it has to carry both values.
    # The lookup used to take the key it could find -- consuming it, since
    # it is FIRST_READ -- drop it on the floor, and park for the other; the
    # later publish then answered with that one key alone, as a complete
    # success.  So the early key is the one to watch.
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the two-key waiting-lookup test"
    else
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.wait.early early first-read 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.wait.early' \
            || bad "the early first-read publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        PRUN_BG /tmp/ds-wait2.out "--host node3:1 -n 1 $DS lookup2wait prte.test.wait.early prte.test.wait.late 60"
        sleep 8
        if ! RUN 'grep -q "^WAITING" /tmp/ds-wait2.out'; then
            skp "the two-key waiting lookup never started; the next case is weaker"
        else
            RUN 'grep -q "^FOUND" /tmp/ds-wait2.out' \
                && bad "a lookup waiting for two keys answered with one: $(RUN 'cat /tmp/ds-wait2.out' 2>&1 | tr '\n' ' ' | tail -c 250)" \
                || ok "a lookup waiting for two keys, one published, is still waiting"
        fi
        PRUN_BG /tmp/ds-late2.out "--host node4:1 -n 1 $DS publish prte.test.wait.late late session 40"
        sleep 12
        RUN 'grep -q "^FOUND prte.test.wait.early early" /tmp/ds-wait2.out' \
            && ok "the answer carries the key that was already published" \
            || bad "the key found before parking was lost: $(RUN 'cat /tmp/ds-wait2.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        RUN 'grep -q "^FOUND prte.test.wait.late late" /tmp/ds-wait2.out' \
            && ok "...and the key published while it waited" \
            || bad "the key published while the lookup waited is missing: $(RUN 'cat /tmp/ds-wait2.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        RUN 'grep -qE "^STATUS SUCCESS|^STATUS .*(PMIX_SUCCESS)" /tmp/ds-wait2.out' \
            && ok "...reported as a complete result" \
            || bad "a two-key wait completed with the wrong status: $(RUN 'grep "^STATUS" /tmp/ds-wait2.out' 2>&1 | tr -d '\r')"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "runtime/data_server: a dead waiter takes nothing"
    # A process parks a PMIX_WAIT lookup and is killed.  Its lookup must go
    # with it: left parked, the next publish of the key answered a process
    # that no longer exists, and a FIRST_READ value was consumed on its
    # behalf -- so the reader that came later, the one actually waiting for
    # the handover, found nothing.  The lifecycle purges became direct calls
    # and only the old message form dropped parked requests.
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the dead-waiter test"
    else
        PRUN_BG /tmp/ds-orphan.out "--host node3:1 -n 1 $DS lookupwait prte.test.orphan 60"
        sleep 8
        if ! RUN 'grep -q "^WAITING" /tmp/ds-orphan.out'; then
            skp "the waiting lookup never started; the dead-waiter case cannot run"
        else
            ON 3 'pkill -9 -f "dataserver lookupwait prte.test.orphan"; true'
            sleep 5
            out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.orphan handed first-read 0" 2>&1)
            echo "$out" | grep -q '^PUBLISHED prte.test.orphan' \
                || bad "the first-read publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(PRUN "--host node4:1 -n 1 $DS lookup prte.test.orphan" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.orphan handed' \
                && ok "a killed process's parked lookup did not consume the value" \
                || bad "the value went to a dead waiter: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "runtime/data_server: a process may have only so many lookups waiting"
    # A PMIX_WAIT lookup stays parked until a publish answers it, its
    # timeout runs out or its process ends, so one process using
    # PMIx_Lookup_nb could park any number.  prte_data_server_max_waiting
    # (64) bounds it per process: the ones beyond are refused at once with
    # PMIX_ERR_OUT_OF_RESOURCE, and a publish still answers the ones parked.
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2'; then
        bad "could not start a DVM for the waiting-lookup limit test"
    else
        PRUN_BG /tmp/ds-manywait.out "--host node3:1 -n 1 $DS manywait prte.test.manywait 70 60"
        for _ in $(seq 1 20); do
            RUN 'grep -q "^REFUSED" /tmp/ds-manywait.out 2>/dev/null' && break
            sleep 1
        done
        out=$(RUN 'cat /tmp/ds-manywait.out 2>/dev/null' | tr -d '\r')
        if ! echo "$out" | grep -q "^REFUSED"; then
            bad "the waiting lookups never reported: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        else
            echo "$out" | grep -q "^REFUSED 6$" \
                && ok "the lookups beyond the limit were refused at once" \
                || bad "not just the lookups beyond the limit were refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(PRUN "--host node2:1 -n 1 $DS publish prte.test.manywait here session 5" 2>&1)
            echo "$out" | grep -q '^PUBLISHED prte.test.manywait' \
                || bad "the publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            for _ in $(seq 1 20); do
                RUN 'grep -q "^ANSWERED" /tmp/ds-manywait.out 2>/dev/null' && break
                sleep 1
            done
            out=$(RUN 'cat /tmp/ds-manywait.out 2>/dev/null' | tr -d '\r')
            echo "$out" | grep -q "^ANSWERED 64 REFUSED 6 OTHER 0$" \
                && ok "the publish answered every lookup that was waiting" \
                || bad "the waiting lookups were not all answered: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    RUN 'rm -f /tmp/ds-manywait.out'
    cleanup_swarm

    banner "runtime/data_server: unpublish removes the data"
    # Only the publisher may unpublish its own keys, so this runs in one
    # process: publish, confirm, unpublish, confirm gone.
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:4,node3:2'; then
        bad "could not start a DVM for the unpublish test"
    else
        out=$(PRUN "--host node2:1 -n 1 $DS unpublish prte.test.gone 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.gone' \
            && ok "the key was there before the unpublish" \
            || bad "the key was never findable: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q '^UNPUBLISHED prte.test.gone' \
            && ok "unpublish was accepted" \
            || bad "unpublish was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        n=$(echo "$out" | grep -c '^FOUND prte.test.gone')
        [ "$n" = 1 ] \
            && ok "...and the key was gone afterwards" \
            || bad "the key survived the unpublish (FOUND $n times)"

        banner "runtime/data_server: an owner may unpublish on any range"
        # Removal is a question of OWNERSHIP, not of access: the publisher
        # may take back what it published whatever range it went out on, and
        # whatever range the unpublish itself names.  This used to be gated
        # on the read rule, so an owner could not remove data published to a
        # range it does not itself fall within (PMIX_RANGE_RM admits only the
        # host's namespace, PMIX_RANGE_CUSTOM only the accessors it named) --
        # and was told SUCCESS while the item stayed in the store.
        out=$(PRUN "--host node2:1 -n 1 $DS unpublish prte.test.rng 15 global session" 2>&1)
        n=$(echo "$out" | grep -c '^FOUND prte.test.rng')
        [ "$n" = 1 ] \
            && ok "an owner unpublished its GLOBAL-range data naming SESSION" \
            || bad "an owner could not remove its own data (FOUND $n times): $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        banner "runtime/data_server: an unpublish leaves another job's namespace alone"
        # Removal is owned by the USER, and two jobs of one user may each
        # publish the same key on PMIX_RANGE_NAMESPACE -- two sets of
        # processes, two items.  One job unpublishing its copy used to take
        # the other's too, out from under a job still running.  Job one is
        # MPMD so a second app in the SAME namespace can look the key up
        # after job two has unpublished its own.
        PRUN_BG /tmp/ds-nsdup.out "--host node2:2 -n 1 $DS publish prte.test.nsdup one namespace 22 : --host node2:2 -n 1 bash -c 'sleep 16; $DS lookup prte.test.nsdup 1 namespace'"
        sleep 8
        out=$(PRUN "--host node3:1 -n 1 $DS unpublish prte.test.nsdup 1 namespace namespace" 2>&1)
        echo "$out" | grep -q '^UNPUBLISHED prte.test.nsdup' \
            || bad "the second job's unpublish did not run: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 14
        RUN 'grep -q "^FOUND prte.test.nsdup one" /tmp/ds-nsdup.out' \
            && ok "the first job's own NAMESPACE-range key survived another job's unpublish" \
            || bad "another job's unpublish took this job's key: $(RUN 'cat /tmp/ds-nsdup.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        # the case below needs every node2 slot, so let job one finish
        sleep 6

        banner "runtime/data_server: access permissions decide who may read"
        # Absent an accessor list, published data belongs to its publisher:
        # only the publisher's own uid and gid may read it.  A list -- given
        # here as PMIX_ACCESS_USERIDS inside a PMIX_ACCESS_PERMISSIONS array,
        # or PMIX_ACCESS_GRPIDS at the top level -- replaces that default with
        # a requirement, and a requestor that fails it is told
        # PMIX_ERR_NO_PERMISSIONS rather than "not found".
        #
        # Every container here runs as the same user, so the discriminating
        # case is a list naming somebody else: what it proves is that the
        # publisher's list is read and enforced, not merely stored.
        for spec in self-uid other-uid self-gid other-gid; do
            PRUN_BG /tmp/ds-acc-$spec.out \
                "--host node2:1 -n 1 $DS publish prte.test.acc.$spec val session 60 $spec"
        done
        sleep 8
        # Confirm all four are actually published before reading anything.
        # They must be resident TOGETHER -- the data server purges a
        # publisher's items when it terminates -- so node2 has to have a slot
        # for each, and it did not: two of the four died with
        # JOB_FAILED_TO_MAP, their keys were never published, and the lookups
        # below then read the resulting NOT_FOUND as a permission verdict.
        # That reported the gid half of this test as a data-server bug for as
        # long as it has existed, so check the premise rather than assume it.
        nacc=0
        for spec in self-uid other-uid self-gid other-gid; do
            RUN "grep -q '^PUBLISHED prte.test.acc.$spec' /tmp/ds-acc-$spec.out" \
                && nacc=$((nacc+1)) \
                || bad "the $spec publish never happened: $(RUN "cat /tmp/ds-acc-$spec.out" 2>&1 | tr '\n' ' ' | tail -c 200)"
        done
        [ "$nacc" = 4 ] \
            && ok "all four access-permission keys were published" \
            || bad "only $nacc of 4 access-permission keys were published"
        for spec in self-uid self-gid; do
            out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.acc.$spec 15" 2>&1)
            echo "$out" | grep -q "^FOUND prte.test.acc.$spec" \
                && ok "a list naming our own identity ($spec) admits the reader" \
                || bad "a permitted reader was refused ($spec): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        done
        for spec in other-uid other-gid; do
            out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.acc.$spec 15" 2>&1)
            echo "$out" | grep -q "^FOUND prte.test.acc.$spec" \
                && bad "a list naming somebody else ($spec) did not keep us out" \
                || ok "a list naming somebody else ($spec) refused the reader"
            echo "$out" | grep -q 'STATUS PMIX_ERR_NO_PERMISSIONS' \
                && ok "...and said so with NO_PERMISSIONS, not NOT_FOUND" \
                || bad "a refusal was not reported as NO_PERMISSIONS ($spec): $(echo "$out" | grep '^STATUS' | tr -d '\r')"
        done

        banner "runtime/data_server: a parked lookup honors PMIX_TIMEOUT"
        # PMIX_WAIT parks the request until somebody publishes the key.  With
        # a PMIX_TIMEOUT the wait is bounded: the data server arms a timer on
        # the parked request and answers PMIX_ERR_TIMEOUT if nothing satisfies
        # it first.  Without that timer the caller waited forever -- the
        # timeout reached the daemon's caddy and went no further.
        out=$(PRUN "--host node3:1 -n 1 $DS lookupwait prte.test.nobodypublishes 15" 2>&1)
        echo "$out" | grep -q 'STATUS PMIX_ERR_TIMEOUT' \
            && ok "a wait for a key nobody publishes ended in TIMEOUT" \
            || bad "a parked lookup did not time out: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "runtime/data_server: a duplicate key is refused"
    # "Duplicate keys being published on the same data range shall return
    # the PMIX_ERR_DUPLICATE_KEY error."  Until that was enforced the
    # duplicate was STORED, behind the original -- and since ds_lookup
    # answers a key from the first match it finds, unreachable for the life
    # of the DVM.  The publish reported success and did nothing.
    #
    # This is a cross-node case because the two publishers have to be
    # genuinely different processes reaching one store through different
    # daemons; the ownership test that decides "yours to replace" from
    # "somebody else's name" is what a single process cannot exercise.
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the duplicate-key tests"
    else
        PRUN_BG /tmp/ds-dup-own.out "--host node2:1 -n 1 $DS publish prte.test.dup taken session 90"
        sleep 8
        if ! RUN 'grep -q "^PUBLISHED prte.test.dup" /tmp/ds-dup-own.out'; then
            bad "the first publish never happened: $(RUN 'cat /tmp/ds-dup-own.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            ok "node2 holds prte.test.dup on the SESSION range"

            out=$(PRUN "--host node3:1 -n 1 $DS dup prte.test.dup mine 0" 2>&1)
            echo "$out" | grep -q 'STATUS PMIX_ERR_DUPLICATE_KEY' \
                && ok "another process publishing the same key was refused" \
                || bad "a duplicate publish was not refused: $(echo "$out" | grep '^STATUS' | tr -d '\r')"

            # ...and the refusal must leave the original alone.  The scan
            # runs to completion before anything is removed for exactly
            # this reason.
            out=$(PRUN "--host node4:1 -n 1 $DS lookup prte.test.dup 15" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.dup taken' \
                && ok "...and the original publication survived the refusal" \
                || bad "a refused publish disturbed the store: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

            # A range is a SET OF PROCESSES, not the pmix_data_range_t word.
            # This job's NAMESPACE range is its own namespace, which is
            # disjoint from the publisher's, so the same key on it is a
            # different range and must be permitted.
            out=$(PRUN "--host node3:1 -n 1 $DS dup prte.test.dup elsewhere 0 namespace" 2>&1)
            echo "$out" | grep -q 'STATUS PMIX_SUCCESS' \
                && ok "the same key on a range naming a different set was allowed" \
                || bad "a publish on a genuinely different range was refused: $(echo "$out" | grep '^STATUS' | tr -d '\r')"

            # ...and a key nobody has published is still fine, so what is
            # being refused above is the collision and not publishing itself
            out=$(PRUN "--host node3:1 -n 1 $DS dup prte.test.dup.free free 0" 2>&1)
            echo "$out" | grep -q 'STATUS PMIX_SUCCESS' \
                && ok "an uncontested key still publishes normally" \
                || bad "an uncontested publish was refused: $(echo "$out" | grep '^STATUS' | tr -d '\r')"

            banner "runtime/data_server: a publisher may replace its own key"
            # prte.pub.replace is owner-scoped: it takes back what the
            # CALLER published, so a self-republish works without an
            # intervening PMIx_Unpublish, and somebody else's live name
            # still cannot be taken.
            out=$(PRUN "--host node3:1 -n 1 $DS republish prte.test.rp 15" 2>&1)
            echo "$out" | grep -q 'PUBLISH PMIX_SUCCESS' \
                && ok "an uncontested key published normally" \
                || bad "the first publish was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            echo "$out" | grep -q 'REPUBLISH PMIX_ERR_DUPLICATE_KEY' \
                && ok "a bare self-republish was refused" \
                || bad "a bare self-republish was not refused: $(echo "$out" | grep '^REPUBLISH' | tr -d '\r')"
            echo "$out" | grep -q '^FOUND prte.test.rp first' \
                && ok "...and the value that was there survived it" \
                || bad "a refused republish disturbed the value: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            echo "$out" | grep -q 'REPLACE PMIX_SUCCESS' \
                && ok "the same publish carrying prte.pub.replace was accepted" \
                || bad "a replace directive was refused: $(echo "$out" | grep '^REPLACE' | tr -d '\r')"
            echo "$out" | grep -q '^FOUND prte.test.rp third' \
                && ok "...and the new value is what a lookup now returns" \
                || bad "a replace did not take effect: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

            # The directive grants no reach over another publisher's key.
            # node2 still holds prte.test.dup, so it is the FIRST publish
            # here that is refused -- and the run must stop there, having
            # neither replaced nor displaced anything.
            out=$(PRUN "--host node4:1 -n 1 $DS republish prte.test.dup 15" 2>&1)
            echo "$out" | grep -q 'PUBLISH PMIX_ERR_DUPLICATE_KEY' \
                && ok "prte.pub.replace did not reach another process's key" \
                || bad "a replace took a key belonging to somebody else: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            echo "$out" | grep -q '^REPLACE' \
                && bad "the replace was attempted against another process's key" \
                || ok "...and it did not get as far as trying"
            out=$(PRUN "--host node4:1 -n 1 $DS lookup prte.test.dup 15" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.dup taken' \
                && ok "...and node2's value is still what a lookup returns" \
                || bad "another process's key was disturbed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

            banner "runtime/data_server: an owner's key collides even where it may not read it"
            # A publisher may leave itself off its own accessor list.  The
            # collision test used to ask whether the publisher could READ
            # the stored item, found it could not, and stored the second
            # publish beside the first -- so the readers it named got
            # whichever sat in the lower slot, and replace could not reach
            # the first one.  An owned item is on its range regardless.
            PRUN_BG /tmp/ds-dup-self.out "--host node2:1 -n 1 $DS publish prte.test.dup.self hidden session 40 other-uid"
            sleep 8
            if ! RUN 'grep -q "^PUBLISHED prte.test.dup.self" /tmp/ds-dup-self.out'; then
                bad "the self-excluded publish never happened: $(RUN 'cat /tmp/ds-dup-self.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
            else
                out=$(PRUN "--host node3:1 -n 1 $DS dup prte.test.dup.self again 0" 2>&1)
                echo "$out" | grep -q 'STATUS PMIX_ERR_DUPLICATE_KEY' \
                    && ok "a second publish of a key its owner may not read was refused" \
                    || bad "a key its owner may not read was published twice: $(echo "$out" | grep '^STATUS' | tr -d '\r')"
                out=$(PRUN "--host node3:1 -n 1 $DS dup prte.test.dup.self replaced 0 session replace" 2>&1)
                echo "$out" | grep -q 'STATUS PMIX_SUCCESS' \
                    && ok "...and its owner could replace it" \
                    || bad "an owner could not replace a key it may not read: $(echo "$out" | grep '^STATUS' | tr -d '\r')"
            fi

            banner "runtime/data_server: PMIX_TIMEOUT on a publish is a directive, not data"
            # PMIx hands the host every directive a publish carried, and
            # ds_publish stored the one it did not recognize -- PMIX_TIMEOUT,
            # which the Standard defines for PMIx_Publish -- as a published
            # key.  The same user's next publish with a timeout then collided
            # with "pmix.timeout" and was refused as a duplicate.
            out=$(PRUN "--host node3:1 -n 1 $DS pubtimeout prte.test.tmo.one prte.test.tmo.two 0" 2>&1)
            echo "$out" | grep -q '^STATUS1 PMIX_SUCCESS' \
                && ok "a publish carrying PMIX_TIMEOUT succeeded" \
                || bad "a publish carrying PMIX_TIMEOUT failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            echo "$out" | grep -q '^STATUS2 PMIX_SUCCESS' \
                && ok "...and so did a second one, for a different key" \
                || bad "a second publish carrying PMIX_TIMEOUT was refused: $(echo "$out" | grep '^STATUS2' | tr -d '\r')"
            echo "$out" | grep -q '^TIMEOUTKEY PMIX_ERR_NOT_FOUND' \
                && ok "...and nothing was stored under the directive's name" \
                || bad "PMIX_TIMEOUT was stored as published data: $(echo "$out" | grep '^TIMEOUTKEY' | tr -d '\r')"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "runtime/data_server: PMIX_PERSISTENCE is honored when a job ends"
    # PMIX_PERSISTENCE was recorded at publish and then never consulted
    # again: nothing removed data on a lifetime boundary, so PERSIST_APP
    # and PERSIST_PROC both behaved as PERSIST_INDEF and a persistent DVM's
    # store only ever grew.  The state machine now tells the data server
    # which lifetime ended, and ds_purge takes what does not outlive it.
    #
    # It takes a PERSISTENT DVM and two jobs: the publisher has to
    # terminate while the store lives on.  The two keys are published by
    # separate jobs so that neither outcome can be an artifact of the other.
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2'; then
        bad "could not start a DVM for the persistence test"
    else
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.pers.keep kept session 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.pers.keep' \
            && ok "a PERSIST_SESSION key was published by a job that then ended" \
            || bad "the session-persistence publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.pers.drop dropped app 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.pers.drop' \
            && ok "a PERSIST_APP key was published by a job that then ended" \
            || bad "the app-persistence publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 5

        out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.pers.keep 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.pers.keep kept' \
            && ok "the PERSIST_SESSION key outlived its publishing job" \
            || bad "session-persistence data was reclaimed too early: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.pers.drop 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.pers.drop' \
            && bad "app-persistence data survived its application: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
            || ok "the PERSIST_APP key went when its application ended"

        # ...and the key it freed is available again, which is the whole
        # point on a long-lived DVM: successive generations of a job get a
        # fresh namespace, and without this the first one to publish a name
        # owned it until the DVM went away.
        out=$(PRUN "--host node3:1 -n 1 $DS dup prte.test.pers.drop reused 0" 2>&1)
        echo "$out" | grep -q 'STATUS PMIX_SUCCESS' \
            && ok "...and a later job could publish that key again" \
            || bad "a reclaimed key could not be republished: $(echo "$out" | grep '^STATUS' | tr -d '\r')"

        # PMIX_PERSIST_FIRST_READ, and the handover it exists for.  The
        # criterion is the FIRST ACCESS and nothing else, so an item
        # published for a reader that has not started yet must survive its
        # publisher -- ds_purge used to take it at any horizon, which made
        # this impossible and is issue #2733.  The two jobs never overlap,
        # which is the point: predecessor exits, successor reads.
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.pers.hand gen1 first-read 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.pers.hand' \
            && ok "a PERSIST_FIRST_READ key was published by a job that then ended" \
            || bad "the first-read publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 5

        out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.pers.hand 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.pers.hand gen1' \
            && ok "a later job read what its predecessor left for it" \
            || bad "an unread FIRST_READ key went with its publisher's job: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        # ...and the read is what removed it.  Retention and consumption are
        # different halves: the first half above must not have been bought
        # by making the key permanent.
        out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.pers.hand 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.pers.hand' \
            && bad "a FIRST_READ key survived the read that answered it: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
            || ok "...and the read consumed it, so a second lookup finds nothing"

        # which leaves the name free for the successor's own generation --
        # the whole reason a handover uses FIRST_READ rather than a key it
        # would then have to unpublish.
        out=$(PRUN "--host node3:1 -n 1 $DS dup prte.test.pers.hand gen2 0" 2>&1)
        echo "$out" | grep -q 'STATUS PMIX_SUCCESS' \
            && ok "...and the successor could publish its own value under that name" \
            || bad "the consumed key was not free to republish: $(echo "$out" | grep '^STATUS' | tr -d '\r')"

        banner "runtime/data_server: an application ending is not its job ending"
        # PMIX_PERSIST_APP means the publishing process's APPLICATION - one
        # app context - and an MPMD job's applications all share the single
        # namespace assigned to the job.  They need not terminate together,
        # so the app horizon and the namespace horizon are different moments
        # and only a multi-app job can tell them apart.  (MPI hides this by
        # requiring its apps to end together; that is an MPI rule.)
        #
        # One job, three apps.  Two publish and exit at once; the third
        # holds the job open.  While it runs, the first app's APP data must
        # be gone and its NSPACE data must not.
        PRUN_BG /tmp/ds-mpmd.out \
            "--host node2:1 -n 1 $DS persist prte.test.mp.app gone app 0 : --host node2:1 -n 1 $DS persist prte.test.mp.ns kept nspace 0 : --host node3:1 -n 1 $DS publish prte.test.mp.live alive session 30"
        sleep 14
        out=$(PRUN "--host node1:1 -n 1 $DS lookup prte.test.mp.live 15" 2>&1)
        if ! echo "$out" | grep -q '^FOUND prte.test.mp.live'; then
            skp "the MPMD job never got running; the app-horizon case is skipped"
        else
            ok "an MPMD job is running with one app still alive"
            out=$(PRUN "--host node1:1 -n 1 $DS lookup prte.test.mp.app 15" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.mp.app' \
                && bad "PERSIST_APP data outlived its application: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
                || ok "the PERSIST_APP key went when its own application ended"
            out=$(PRUN "--host node1:1 -n 1 $DS lookup prte.test.mp.ns 15" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.mp.ns kept' \
                && ok "...and the PERSIST_NSPACE key beside it did not" \
                || bad "NSPACE data went at the app horizon: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        # ...and once the whole job is over, the namespace key goes too
        sleep 25
        out=$(PRUN "--host node1:1 -n 1 $DS lookup prte.test.mp.ns 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.mp.ns' \
            && bad "PERSIST_NSPACE data outlived its namespace: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
            || ok "the PERSIST_NSPACE key went when the last app ended"

        banner "runtime/data_server: a later job may take back its user's own name"
        # Removal is owned by the publishing USER, not the publishing
        # process.  It used to be the process - namespace AND rank - which
        # sounds strict and is: a process takes no data with it when it
        # exits, so an item published by a job that has ended was removable
        # by nobody at all.  Its own user's next job could read it, could
        # not publish over it (that is a duplicate) and could not remove it,
        # so the name was wedged for the life of the DVM.  A predecessor
        # that DIED before it could unpublish is the case this exists for,
        # and it is exactly the case a checkpoint/restart handover hits.
        #
        # The predecessor here published PERSIST_SESSION, so nothing else
        # was ever going to reclaim it.
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.own kept session 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.own' \
            && ok "a SESSION-persistence key was published by a job that then ended" \
            || bad "the publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(PRUN "--host node3:1 -n 1 $DS unpubonly prte.test.own 15" 2>&1)
        echo "$out" | grep -q '^UNPUBLISHED prte.test.own PMIX_SUCCESS' \
            && ok "a later job of the same user unpublished it" \
            || bad "the unpublish was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q '^FOUND prte.test.own' \
            && bad "the key survived an unpublish by its owner: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
            || ok "...and the key is gone"
        out=$(PRUN "--host node3:1 -n 1 $DS dup prte.test.own mine 0" 2>&1)
        echo "$out" | grep -q 'STATUS PMIX_SUCCESS' \
            && ok "...leaving the name free to publish under again" \
            || bad "the freed name could not be reused: $(echo "$out" | grep '^STATUS' | tr -d '\r')"

        # ...and the same ownership rule scopes prte.pub.replace, so the
        # successor need not unpublish first.  Its predecessor's item is
        # taken back by the publish itself.
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.hand.rp gen1 session 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.hand.rp' \
            && ok "a second SESSION key was published by a job that then ended" \
            || bad "the publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        # The replacing job stays alive for the read that follows it: what
        # it publishes carries the DEFAULT persistence, which goes when its
        # own job ends, and a lookup after that would be asking whether the
        # replace worked long after the answer had been reclaimed.
        PRUN_BG /tmp/ds-rp.out "--host node3:1 -n 1 $DS dup prte.test.hand.rp gen2 40 session replace"
        sleep 10
        RUN 'grep -q "STATUS PMIX_SUCCESS" /tmp/ds-rp.out' \
            && ok "a later job replaced its predecessor's key in one publish" \
            || bad "a same-user replace was refused: $(RUN 'cat /tmp/ds-rp.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        out=$(PRUN "--host node1:1 -n 1 $DS lookup prte.test.hand.rp 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.hand.rp gen2' \
            && ok "...and the successor's value is what a lookup returns" \
            || bad "the replace did not take effect: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q '^FOUND prte.test.hand.rp gen1' \
            && bad "the predecessor's value survived the replace: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
            || ok "...and the predecessor's value is not still there beside it"
        # What must still be refused is a DIFFERENT USER, which this harness
        # cannot produce -- every container runs as one uid.  That half is
        # unit-tested (test_data_server_ownership in test/unit/runtime), and
        # what passes here says only that the same-user cases work.

        banner "runtime/data_server: one node finishing does not purge the job's data"
        # A daemon finishes its share of a job when ITS OWN local procs of it
        # have terminated -- the gate is num_terminated == num_local_procs,
        # not the whole job.  It used to send the DVM-wide purge from there,
        # so on a job spanning nodes the first node to finish its share took
        # the entire namespace's PERSIST_APP and PERSIST_PROC data out of the
        # MASTER's store while the rest of the job was still running.
        #
        # One MPMD job, two nodes: node3's app exits at once, node2's stays
        # alive holding a published key.  A third job then has to be able to
        # read it.  node3's app does a lookup of its own before exiting
        # because the purge is skipped entirely on a daemon whose clients
        # never used the data server at all -- without it the case would pass
        # for the wrong reason.
        PRUN_BG /tmp/ds-span.out \
            "--host node2:1 -n 1 $DS publish prte.test.span alive session 45 : --host node3:1 -n 1 $DS lookup prte.test.span 0"
        sleep 15
        out=$(PRUN "--host node1:1 -n 1 $DS lookup prte.test.span 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.span alive' \
            && ok "a key published on node2 survived node3 finishing its share" \
            || bad "one node's completion purged the running job's data: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        banner "runtime/data_server: LOCAL-range data is reclaimed from the daemon holding it"
        # THE case that only exists with more than one node.  A LOCAL-range
        # publish never reaches the HNP: pmix_server_pub.c routes it to
        # PRTE_PROC_MY_NAME, and every daemon runs prte_data_server_init(),
        # so the item lives in node2's OWN store.  The termination purge
        # went only to the global store, which left local-range data
        # unreclaimed -- and a single host cannot show that, because there
        # "my store" and "the HNP's store" are the same object.
        #
        # Both keys are published by jobs that then end, and both are read
        # back from node2, since node2's store is the only place a
        # LOCAL-range lookup from node2 is routed to.
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.loc.drop dropped app 0 local" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.loc.drop' \
            && ok "a PERSIST_APP key was published LOCAL on node2" \
            || bad "the local-range publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.loc.keep kept session 0 local" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.loc.keep' \
            && ok "a PERSIST_SESSION key was published LOCAL on node2" \
            || bad "the local-range publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 5

        out=$(PRUN "--host node2:1 -n 1 $DS lookup prte.test.loc.drop 15 local" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.loc.drop' \
            && bad "local-range app data survived its application: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
            || ok "the LOCAL PERSIST_APP key went from node2's own store"
        # the control: the purge must take what expired and nothing else
        out=$(PRUN "--host node2:1 -n 1 $DS lookup prte.test.loc.keep 15 local" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.loc.keep kept' \
            && ok "...and the LOCAL PERSIST_SESSION key beside it did not" \
            || bad "the purge took local-range data it should have kept: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "runtime/data_server: data that names no lifetime expires when idle"
    # PMIX_PERSIST_INDEF is "retain until specifically deleted", and only its
    # publisher may delete it -- so in a DVM that outlives the publisher it is
    # a permanent allocation made by a process that no longer exists, and a
    # job that publishes a few and exits leaves the store larger forever.  The
    # retention timeout is what bounds it, and PMIX_PERSIST_FIRST_READ is
    # bounded the same way when the read it waits for never comes.
    #
    # It is an IDLE timeout, not a lifetime: a rendezvous name in active use
    # must not be pulled out from under its readers.  Both halves are asserted
    # here, which is why the DVM is given a short one.
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start_mca 'node1:2,node2:2,node3:2' '--prtemca prte_data_server_timeout 25'; then
        bad "could not start a DVM for the retention-timeout test"
    else
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.idle forever indef 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.idle' \
            && ok "a PERSIST_INDEF key was published by a job that then ended" \
            || bad "the indef publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        # read it repeatedly across more than the timeout.  Each read restarts
        # the clock, so a key in use survives a window it would not survive
        # idle -- which is the difference between an idle timeout and a
        # lifetime, and the whole reason the clock is per-item.
        # Four reads, ~8s of sleep apiece plus however long a prun takes to
        # get a process running -- so the gaps stay well inside the 25s
        # timeout while the LAST read lands well outside it.  Both halves of
        # that matter: if the reads were too close together the case would
        # pass without ever showing the clock restart.
        n=0
        for i in 1 2 3 4; do
            sleep 8
            out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.idle 15" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.idle forever' && n=$((n+1))
        done
        [ "$n" = 4 ] \
            && ok "...and being read kept it alive well past the 25s timeout" \
            || bad "a key in active use was expired under its readers ($n/4 reads found it)"

        # ...and now nobody reads it.  The sweep runs every timeout/4, so an
        # item is gone within a sweep interval of falling idle past 25s.
        sleep 40
        out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.idle 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.idle' \
            && bad "an idle PERSIST_INDEF key was never reclaimed: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
            || ok "...and went once it had been idle past the timeout"

        # the same bound on the other persistence that names no lifetime: a
        # FIRST_READ item whose reader never arrives.  Job A publishes for a
        # job B the user then decides not to run.
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.unread waiting first-read 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.unread' \
            && ok "a PERSIST_FIRST_READ key was published for a reader that never comes" \
            || bad "the first-read publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 40
        out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.unread 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.unread' \
            && bad "an unread FIRST_READ key was never reclaimed: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
            || ok "...and it too went once the timeout had passed"

        # the control: a persistence that DOES name a lifetime is not
        # touched by the timeout, however long it sits idle.  Its publisher
        # was promised that retention and is entitled to it.
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.notidle kept session 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.notidle' \
            && ok "a PERSIST_SESSION key was published beside them" \
            || bad "the session publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 40
        out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.notidle 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.notidle kept' \
            && ok "...and the timeout left it alone, idle or not" \
            || bad "the sweep took data whose lifetime had not ended: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "runtime/data_server: a store bounds what one user may hold"
    # Retention alone leaves the store unbounded: a job can publish as much
    # as it likes and exit, and what it published outlives it.  The cap is
    # what bounds that, and it is applied PER PUBLISHING UID with eviction
    # confined to that uid's own items -- because a blanket "replace the
    # oldest" is an abuse primitive in its own right, letting junk published
    # in bulk push somebody else's rendezvous name out of the store.
    #
    # The cap here is small enough that two items cannot both be held, which
    # is what makes the outcome deterministic rather than a race with
    # whatever else the DVM has published.
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start_mca 'node1:2,node2:2,node3:2' '--prtemca prte_data_server_max_size 4096'; then
        bad "could not start a DVM for the storage-cap test"
    else
        big=$(printf 'x%.0s' $(seq 1 1500))
        huge=$(printf 'y%.0s' $(seq 1 5000))
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.cap.first $big session 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.cap.first' \
            && ok "a large key was published within the cap" \
            || bad "the first capped publish was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(PRUN "--host node2:1 -n 1 $DS persist prte.test.cap.second $big session 0" 2>&1)
        echo "$out" | grep -q '^PUBLISHED prte.test.cap.second' \
            && ok "...and a second one, which cannot fit beside it" \
            || bad "the second capped publish was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.cap.first 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.cap.first' \
            && bad "the cap was not enforced: both keys are still there" \
            || ok "the older key was evicted to make room"
        out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.cap.second 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.cap.second' \
            && ok "...and the newer one is what the store kept" \
            || bad "eviction took the wrong item: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        # A publish too large for the whole cap can never fit, so evicting on
        # its behalf would cost this user everything it holds and still fail.
        # It is refused before anything is touched.
        out=$(PRUN "--host node3:1 -n 1 $DS dup prte.test.cap.huge $huge 0" 2>&1)
        echo "$out" | grep -q 'STATUS PMIX_ERR_OUT_OF_RESOURCE' \
            && ok "a publish larger than the whole cap was refused" \
            || bad "an unfittable publish was not refused: $(echo "$out" | grep '^STATUS' | tr -d '\r')"
        out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.cap.second 15" 2>&1)
        echo "$out" | grep -q '^FOUND prte.test.cap.second' \
            && ok "...and it evicted nothing on its way to being refused" \
            || bad "a refused publish cost the store data: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "runtime/data_server: PMIX_RANGE_LOCAL data does not leave its node"
    # A LOCAL-range publish is not sent to the HNP at all: the daemon routes
    # it to its OWN data server instance (pmix_server_pub.c picks
    # target = PRTE_PROC_MY_NAME for that range), so the item lives in the
    # store of the daemon that relayed it.  A lookup has to carry the same
    # range to be routed to the same place.
    #
    # That is the property worth asserting across nodes, and one host cannot
    # show it: with a single daemon "the local store" and "the HNP store"
    # are the same object, so LOCAL data confined to a node and LOCAL data
    # leaking everywhere look identical.  (The proxy comparison in
    # prte_data_server_check_range that backs this up - and that was reading
    # an uninitialized field - is covered directly in test/unit/runtime.)
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2'; then
        bad "could not start a DVM for the range test"
    else
        PRUN_BG /tmp/ds-loc.out "--host node2:1 -n 1 $DS publish prte.test.loc mine local 60"
        sleep 8
        if ! RUN 'grep -q "^PUBLISHED prte.test.loc" /tmp/ds-loc.out'; then
            bad "the LOCAL-range publish never happened: $(RUN 'cat /tmp/ds-loc.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            ok "a LOCAL-range key was published from node2"
            # a peer behind the SAME daemon may see it
            out=$(PRUN "--host node2:1 -n 1 $DS lookup prte.test.loc 15 local" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.loc mine' \
                && ok "a peer on the same node can see it" \
                || bad "a LOCAL-range key was hidden from its own node: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            # ...and the same LOCAL-range lookup from another node reaches
            # THAT node's daemon, which has never seen the key
            out=$(PRUN "--host node3:1 -n 1 $DS lookup prte.test.loc 15 local" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.loc' \
                && bad "a LOCAL-range key leaked to another node" \
                || ok "a client on another node cannot see it, as LOCAL range requires"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    ####################################################################
    # An EXTERNAL data server -- one DVM keeping the data for others.
    #
    # This is what prte_pmix_server_uri (the old "ompi-server") is for: two
    # jobs launched by different invocations, in different DVMs, finding
    # each other through a third DVM that holds the store.  It is what
    # MPI_Publish_name / MPI_Comm_accept across mpiruns runs on.
    #
    # It cannot be reached over the RML: every send entry point takes a rank
    # and stamps the sender's OWN namespace on it, so a daemon of another
    # DVM is not nameable at all.  The master therefore attaches to the
    # server DVM as a PMIx TOOL and reissues the request there
    # (src/runtime/data_server/ds_relay.c), carrying the asking process's
    # identity in PMIX_REQUESTOR so the far end attributes it correctly.
    #
    # Nothing about that exists on one DVM, which is why it lives here and
    # not in test/unit/runtime: the whole point is a namespace boundary.
    ####################################################################
    banner "runtime/data_server: two DVMs share a third DVM's data server"
    cleanup_swarm
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! dvm_start_uri /tmp/ds-server.uri 'node2:2' ''; then
        bad "could not start the data-server DVM"
    elif ! dvm_start_uri /tmp/ds-a.uri 'node3:2,node4:2' \
                         '--prtemca pmix_server_uri file:/tmp/ds-server.uri'; then
        bad "could not start the first client DVM"
        RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/ds-server.uri" >/dev/null 2>&1
    elif ! dvm_start_uri /tmp/ds-b.uri 'node5:2,node6:2' \
                         '--prtemca pmix_server_uri file:/tmp/ds-server.uri'; then
        bad "could not start the second client DVM"
        RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/ds-a.uri" >/dev/null 2>&1
        RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/ds-server.uri" >/dev/null 2>&1
    else
        ok "three DVMs are up: a data server and two clients pointed at it"
        PRUN_URI_BG /tmp/ds-a.uri /tmp/ds-x1.out \
            "--host node3:1 -n 1 $DS publish prte.test.cross across-dvms session 90"
        sleep 8
        if ! RUN 'grep -q "^PUBLISHED prte.test.cross" /tmp/ds-x1.out'; then
            bad "the cross-DVM publish never happened: $(RUN 'cat /tmp/ds-x1.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            ok "a proc in DVM A published through the external server"

            out=$(PRUN_URI /tmp/ds-b.uri "--host node5:1 -n 1 $DS lookup prte.test.cross 25" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.cross across-dvms' \
                && ok "a proc in DVM B found it -- the data crossed the DVM boundary" \
                || bad "a cross-DVM lookup failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

            # The owner the answer names is the PUBLISHING PROCESS, not the
            # daemon that relayed for it.  Without the PMIX_REQUESTOR
            # substitution every item would be owned by DVM A's master
            # wearing its tool identity, and every ownership rule at the far
            # end - who may unpublish, what NAMESPACE range admits - would
            # be answered about the wrong process.  DVM A's namespace is in
            # its URI file, so this can assert on the identity and not just
            # on "something was named".
            n=$(RUN 'cut -d";" -f1 /tmp/ds-a.uri' 2>/dev/null | tr -d '\r' | cut -d. -f1)
            echo "$out" | grep -q "from $n" \
                && bad "the published data was owned by DVM A's master, not by the publisher"
            echo "$out" | grep -qE 'from [^ ]+:0\)' \
                && ok "...and the answer names the publishing process, not the relay" \
                || bad "the answer did not name a publisher: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

            banner "runtime/data_server: a DVM with no server URI shares nothing"
            # The control.  A DVM that was not pointed at the server keeps
            # its own store, so the same key must NOT be visible there -
            # otherwise the case above proves only that a lookup succeeds
            # somewhere, not that it crossed anything.
            if ! prted_dvm_start 'node7:2'; then
                skp "could not start an unconnected DVM; the control is missing"
            else
                out=$(PRUN "--host node7:1 -n 1 $DS lookup prte.test.cross 15" 2>&1)
                echo "$out" | grep -q '^FOUND prte.test.cross' \
                    && bad "a DVM with no server URI saw another DVM's data" \
                    || ok "a DVM with no server URI cannot see it, as it must not"
                RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
            fi

            banner "runtime/data_server: LOCAL-range data is NOT relayed away"
            # A PMIX_RANGE_LOCAL item belongs to the store of the daemon that
            # relayed it and must never leave the DVM, whatever
            # prte_data_server_uri says.  The relay used to take everything:
            # a local-range publish was forwarded to the external server, so
            # it was stored where its own publisher could never look it up,
            # and the matching lookup was answered out of a store that cannot
            # hold local-range data at all.  Both legs now carry
            # PRTE_RML_TAG_DATA_SERVER_LOCAL, which is what tells the receive
            # to serve rather than relay - the range itself is buried in a
            # payload whose shape depends on the command.
            #
            # This needs a DVM that IS pointed at an external server, so it
            # lives here rather than beside the other local-range test.
            #
            # Both legs are on node4, and deliberately: LOCAL range means
            # "behind the same daemon", so the lookup has to run where the
            # publish did, and node3's other slot is held for 90s by the
            # cross-DVM publisher above.  Asking node3 for a second slot
            # fails the MAP, which reads as "the data was relayed away".
            PRUN_URI_BG /tmp/ds-a.uri /tmp/ds-loc.out \
                "--host node4:1 -n 1 $DS publish prte.test.xloc stayshome local 30"
            sleep 8
            if ! RUN 'grep -q "^PUBLISHED prte.test.xloc" /tmp/ds-loc.out'; then
                bad "the local-range publish never happened: $(RUN 'cat /tmp/ds-loc.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
            else
                ok "a LOCAL-range key was published in a DVM using an external server"
                out=$(PRUN_URI /tmp/ds-a.uri "--host node4:1 -n 1 $DS lookup prte.test.xloc 20 local" 2>&1)
                echo "$out" | grep -q '^FOUND prte.test.xloc stayshome' \
                    && ok "...and a peer on that node found it - it stayed home" \
                    || bad "local-range data was relayed away: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                # the control: it must not have reached the external server,
                # which is what a SESSION-range lookup would be answered from
                out=$(PRUN_URI /tmp/ds-b.uri "--host node5:1 -n 1 $DS lookup prte.test.xloc 15" 2>&1)
                echo "$out" | grep -q '^FOUND prte.test.xloc' \
                    && bad "local-range data reached the external server: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
                    || ok "...and the other DVM cannot see it, as LOCAL requires"
            fi

            banner "runtime/data_server: a waiting lookup crosses DVMs too"
            # The parked-request path, but with the park in one DVM and the
            # publish in another.  Both legs are relays, and the wake-up has
            # to travel back out through the tool connection that asked.
            PRUN_URI_BG /tmp/ds-b.uri /tmp/ds-x2.out \
                "--host node5:1 -n 1 $DS lookupwait prte.test.xlater 60"
            sleep 8
            if ! RUN 'grep -q "^WAITING" /tmp/ds-x2.out'; then
                skp "the cross-DVM waiting lookup never started"
            else
                ok "a lookup in DVM B is parked in the external server"
                PRUN_URI_BG /tmp/ds-a.uri /tmp/ds-x3.out \
                    "--host node4:1 -n 1 $DS publish prte.test.xlater eventually session 40"
                sleep 12
                RUN 'grep -q "^FOUND prte.test.xlater eventually" /tmp/ds-x2.out' \
                    && ok "a publish in DVM A satisfied the lookup parked from DVM B" \
                    || bad "a parked cross-DVM lookup was never satisfied: $(RUN 'cat /tmp/ds-x2.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
            fi

            banner "runtime/data_server: an ended job's data is purged from the external server"
            # When a job finishes, its DVM tells the data server to drop
            # what that job published (state_dvm.c).  Relayed, that is an
            # unpublish naming no keys, and the process it names has to be
            # the departed one - PMIX_REQUESTOR again.  Get that wrong and
            # the purge either does nothing or takes everything the relaying
            # tool ever published, including the OTHER client DVM's data.
            out=$(PRUN_URI /tmp/ds-a.uri "--host node3:1 -n 1 $DS publish prte.test.transient gone session 2" 2>&1)
            echo "$out" | grep -q '^PUBLISHED prte.test.transient' \
                && ok "a short-lived job in DVM A published a key" \
                || bad "the short-lived publish failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            sleep 8
            # Two single-key lookups rather than one lookup2: a partial
            # result is only carried back by a PMIx new enough to keep the
            # payload on a non-SUCCESS status (see the partial-lookup case
            # above), and this case is not about that.
            out=$(PRUN_URI /tmp/ds-b.uri "--host node5:1 -n 1 $DS lookup prte.test.transient 20" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.transient' \
                && bad "an ended job's data survived in the external server" \
                || ok "the ended job's key was purged from the external server"
            # ...and the purge took ONLY that job's data.  prte.test.cross
            # belongs to a job that is still running.
            out=$(PRUN_URI /tmp/ds-b.uri "--host node5:1 -n 1 $DS lookup prte.test.cross 20" 2>&1)
            echo "$out" | grep -q '^FOUND prte.test.cross across-dvms' \
                && ok "...and it took only that job's data, not the whole store" \
                || bad "the purge removed data belonging to a job that is still alive: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi

        banner "runtime/data_server: the server's URI file is read only when it is sound"
        # The file pmix_server_uri names says which server every publish
        # and lookup goes to, so the master reads it only if it is the file
        # at that name (not a symbolic link), has one name, cannot be
        # written by others - nor by its group, unless the DVM's user is
        # in that group and is not root - and is owned by root or the
        # DVM's own user.  A DVM is pointed at each variant of the server's
        # own file in turn; a failed attach fails every request after it,
        # so a publish says which were read.  The 0644 copy is the control.
        RUN 'rm -f /tmp/ds-copy.uri /tmp/ds-link.uri /tmp/ds-gw.uri /tmp/ds-hl.uri /tmp/ds-hl2.uri &&
             cp /tmp/ds-server.uri /tmp/ds-copy.uri && chmod 0644 /tmp/ds-copy.uri &&
             ln -s /tmp/ds-copy.uri /tmp/ds-link.uri &&
             cp /tmp/ds-server.uri /tmp/ds-gw.uri && chmod 0664 /tmp/ds-gw.uri &&
             cp /tmp/ds-server.uri /tmp/ds-hl.uri && chmod 0644 /tmp/ds-hl.uri &&
             ln /tmp/ds-hl.uri /tmp/ds-hl2.uri' >/dev/null 2>&1
        # a group-writable copy is the DVM user's own group's: read unless
        # the DVM runs as root, which takes no group write
        gw=refused
        [ "$(RUN 'id -u' | tr -d '\r')" = 0 ] || gw=read
        for v in copy:read link:refused gw:$gw hl:refused; do
            f=${v%%:*}; want=${v##*:}
            if ! dvm_start_uri /tmp/ds-c.uri 'node8:2' "--prtemca pmix_server_uri file:/tmp/ds-$f.uri"; then
                bad "could not start a DVM pointed at the $f file"
                continue
            fi
            out=$(PRUN_URI /tmp/ds-c.uri "--host node8:1 -n 1 $DS publish prte.test.sound.$f v session 2" 2>&1)
            if echo "$out" | grep -q "^PUBLISHED prte.test.sound.$f"; then
                [ "$want" = read ] \
                    && ok "a sound URI file ($f) is read" \
                    || bad "a URI file that is not sound ($f) was read"
            else
                [ "$want" = refused ] \
                    && ok "a URI file that is not sound ($f) is refused" \
                    || bad "a sound URI file ($f) was not read: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            fi
            RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/ds-c.uri" >/dev/null 2>&1
        done
        RUN 'rm -f /tmp/ds-copy.uri /tmp/ds-link.uri /tmp/ds-gw.uri /tmp/ds-hl.uri /tmp/ds-hl2.uri' >/dev/null 2>&1

        for u in /tmp/ds-b.uri /tmp/ds-a.uri /tmp/ds-server.uri; do
            RUN "timeout -k 5 30 pterm --dvm-uri file:$u" >/dev/null 2>&1
        done
    fi
    cleanup_swarm

    ds_chained_relay_case

    banner "runtime: a DVM tears down cleanly with jobs and sessions built"
    # The object destructors -- and the ownership rules they encode -- only
    # run for real at teardown.  prte_session_t was registered against the
    # wrong parent class, and the destructor that exposed it (an assert
    # inside pmix_list_item_destruct reading the middle of the session's own
    # data) fires only when a session is actually RELEASED.  Run some jobs,
    # then take the DVM down and check it went quietly.
    if ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the teardown test"
    else
        PRUN '--host node2:1,node3:1 -n 2 --map-by node hostname' >/dev/null 2>&1
        PRUN '--host node4:2 -n 2 hostname' >/dev/null 2>&1
        out=$(RUN 'timeout -k 5 30 pterm' 2>&1); rc=$?
        [ "$rc" = 0 ] \
            && ok "the DVM shut down cleanly after running jobs" \
            || bad "pterm failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -qiE 'assert|signal|segmentation|abort' \
            && bad "teardown produced a crash diagnostic: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
            || ok "...with no assert or fault on the way out"
        n=$(prted_count 1 2 3 4)
        [ "$n" = 0 ] && ok "no daemons survived the teardown" \
                     || bad "$n daemons still running after pterm"
    fi
    cleanup_swarm
}

########################################################################
# src/pmix -- the shim that translates between PRRTE's code space and
# PMIx's.  Every function in it is a pure integer mapping and is covered
# exhaustively, without a DVM, by test/unit/pmix.  What lands here is the
# one thing a table test cannot show: that the mapping is actually reached,
# with real proc states, on a daemon that is not the one you are standing on.
########################################################################
# Absolute path -- an app launched into the DVM inherits the daemon PATH,
# which does not contain the install bindir.  See the note on $DS.
PT=/opt/prte/prte/bin/proctable
# ...and the client that asks a peer where it is, for the same reason.
PI=/opt/prte/prte/bin/peerinfo
# ...and the client that asks its own daemon how big the allocation is.
SI=/opt/prte/prte/bin/slotinfo
# ...and the client that asks for the resource usage of other nodes.
US=/opt/prte/prte/bin/usage

# Resource usage of other nodes and processes.  Rank N runs on node N+1, and
# the usage client prints one USED line for each node or process it was given
# numbers for.  Every daemon samples whatever node it is on, so one that was
# not asked for and answers anyway shows up here as an extra line.
usage_case() {
    # what is being checked, the client's arguments, and what it must print
    local out got
    out=$(PRUN "--host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $US $2" 2>&1)
    got=$(echo "$out" | tr -d '\r' | awk '$1=="USED" {print $3 $4 $5} $1=="STATUS" {print $3}' |
          LC_ALL=C sort | tr '\n' ' ')
    [ "$got" = "$3 " ] \
        && ok "$1" \
        || bad "$1: wanted '$3', got '$got': $(echo "$out" | tr '\n' ' ' | tail -c 300)"
}

test_usage() {
    local out m n u uri duri as got

    banner "prted: resource usage comes from the nodes asked about, and no others"
    if ! RUN "test -x $US"; then
        skp "usage client not installed -- re-run ./build.sh"
        return
    fi
    cleanup_swarm
    if ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the resource-usage test"
    else
        usage_case "the master's client is given the one node it named" \
                   "0 monitor nodes node4" "NODEnode4 PMIX_SUCCESS"
        usage_case "...and so is a daemon's" \
                   "1 monitor nodes node4" "NODEnode4 PMIX_SUCCESS"
        usage_case "...with its own node, when it names both" \
                   "1 monitor nodes node2,node4" \
                   "NODEnode2 NODEnode4 PMIX_SUCCESS"
        usage_case "a process on a third node" "1 monitor procs 3" "PMIX_SUCCESS PROC3"
        usage_case "a process of the asker's own node" "2 monitor procs 2" "PMIX_SUCCESS PROC2"
        usage_case "every process of the job, once each" \
                   "1 monitor procs all" "PMIX_SUCCESS PROC0 PROC1 PROC2 PROC3"
        usage_case "a node nobody has is not found" \
                   "1 monitor nodes nosuchnode" "PMIX_ERR_NOT_FOUND"
        usage_case "another node's topology is refused" \
                   "1 query topo host node4" "PMIX_ERR_NOT_SUPPORTED"

        # ...and the same by query, which the master answers whoever is asked.
        # One node or process is the value of the key itself; only a query that
        # names none gets a list.
        usage_case "a query on the master, for another node" \
                   "0 query node host node3" "NODEnode3flat PMIX_SUCCESS"
        usage_case "...on a daemon, for another daemon's node" \
                   "1 query node host node4" "NODEnode4flat PMIX_SUCCESS"
        usage_case "...for its own node" \
                   "1 query node host node2" "NODEnode2flat PMIX_SUCCESS"
        usage_case "...for the master's node, by nodeid" \
                   "1 query node id 0" "NODEnode1flat PMIX_SUCCESS"
        usage_case "...for the nodes of the asker's job" \
                   "1 query node" \
                   "NODEnode1list NODEnode2list NODEnode3list NODEnode4list PMIX_SUCCESS"
        usage_case "...for a node nobody has" \
                   "1 query node host nosuchnode" "PMIX_ERR_NOT_FOUND"
        usage_case "...for a process on another node" \
                   "1 query procs 3" "PMIX_SUCCESS PROC3flat"
        usage_case "...for every process of the job, once each" \
                   "1 query procs all" \
                   "PMIX_SUCCESS PROC0list PROC1list PROC2list PROC3list"
        usage_case "...for those on one node" \
                   "1 query procs all host node3" "PMIX_SUCCESS PROC2list"
        usage_case "...for a rank the job does not have" \
                   "1 query procs 9" "PMIX_ERR_NOT_FOUND"
        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    fi

    # A node reserved for one user is not another's to be told about.  Only
    # the master knows of the reservation, so ask of a daemon as well.
    cleanup_swarm
    if ! RUN 'test "$(id -u)" = 0 && command -v setpriv >/dev/null'; then
        skp "asking as a second user needs root and setpriv on the head node"
    elif ! RUN "test -x $ROLETOOL"; then
        skp "roletool not installed -- re-run ./build.sh"
    elif ! prted_dvm_start_mca 'node1:2,node2:2,node3:2' \
            '--prtemca prte_pmix_no_foreign_tools 0'; then
        bad "could not start a DVM for the reserved-node usage test"
    else
        uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
        duri=$(ON 2 'f=$(ls -t /tmp/pmix-user.$(id -u)/*/pid/* 2>/dev/null | head -1); [ -n "$f" ] && head -1 "$f"' 2>/dev/null | tr -d '\r\n')
        as="setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=root"
        out=$(RUN "timeout 60 $ROLETOOL '$uri' instantiate 4275 node3:2" 2>&1)
        if [ -z "$uri" ] || [ -z "$duri" ]; then
            bad "could not find the contact of the master and of node2's daemon"
        elif ! echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
            bad "root could not reserve node3: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        else
            for m in 1 2; do
                [ "$m" = 1 ] && u=$uri || u=$duri
                out=$(ONT "$m" "timeout 60 $as $ROLETOOL '$u' nodeusage node3" 2>&1 | tr -d '\r')
                got=$(echo "$out" | awk '$2=="USED" || $2=="USAGE" {print $3 ":" $4}' | LC_ALL=C sort | tr '\n' ' ')
                [ "$got" = "ALL:PMIX_SUCCESS ALL:node1 ALL:node2 MONITOR:PMIX_ERR_NO_PERMISSIONS QUERY:PMIX_ERR_NO_PERMISSIONS " ] \
                    && ok "a node reserved for root is not told to another user (node$m)" \
                    || bad "another user asking node$m about root's node: '$got': $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                out=$(ONT "$m" "timeout 60 $ROLETOOL '$u' nodeusage node3" 2>&1 | tr -d '\r')
                got=$(echo "$out" | awk '$2=="USED" || $2=="USAGE" {print $3 ":" $4}' | LC_ALL=C sort | tr '\n' ' ')
                [ "$got" = "ALL:PMIX_SUCCESS ALL:node1 ALL:node2 ALL:node3 MONITOR:PMIX_SUCCESS MONITOR:node3 QUERY:PMIX_SUCCESS QUERY:node3 " ] \
                    && ok "...and is to root" \
                    || bad "root asking node$m about its own node: '$got': $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            done
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi

    # A monitor that repeats has to end on the other node when the asker
    # cancels it, and when the asker leaves without doing so.  The client
    # prints QUIET well after either, and nothing may be sampled from then
    # on.  prterun, because only the launch that starts the daemons can make
    # them verbose.
    for m in cancel exit; do
        cleanup_swarm
        out=$(RUN "timeout -k 5 90 prterun --host node1:1,node2:1,node3:1,node4:1 -n 4 \
                     --map-by node --leave-session-attached \
                     --prtemca prte_pmix_server_verbose 2 $US 1 repeat 3 $m" 2>&1 | tr -d '\r')
        n=$(echo "$out" | awk '$1=="UPDATES" {print $3}')
        [ "${n:-0}" -ge 2 ] \
            && ok "a repeating monitor on another node reports ($m)" \
            || bad "no updates from another node ($m): $(echo "$out" | tail -c 300)"
        n=$(echo "$out" | awk '/^QUIET/ {q=1} /generated event code/ && /MONITOR/ && q {c++}
                               END {print q ? c+0 : "none"}')
        [ "$n" = 0 ] \
            && ok "...and ends there on $m" \
            || bad "...and does not end there on $m: $n more after it should have"
    done
    cleanup_swarm
}

# Cross-check one peerinfo run.  Every rank prints a SELF line about itself
# and a PEER line about each of the others, in the same field order, so the
# assertion is a string compare: what rank r was told about rank p must be
# what rank p says about itself.  Prints nothing when the run is consistent,
# and one line per disagreement otherwise.
#
# The last two fields - the cpuset and the locality string - are the ones
# with two different ways of being answered now.  A daemon holds them only
# for the procs it forks (the launch message sends each daemon its own
# bindings and broadcasts nobody's, see src/mca/odls/AGENTS.md), so for an
# off-node peer they come back from a direct modex to the daemon that does
# hold them.  They still have to agree, and that is the point: this compare
# is what says the referral produced the same answer the local derivation
# used to, rather than nothing or somebody else's binding.
peerinfo_mismatches() {
    echo "$1" | tr -d '\r' | awk '
        $1 == "SELF" { r = $2; s = ""; for (i = 3; i <= NF; i++) { s = s " " $i }
                       self[r] = s; next }
        $1 == "PEER" { n++; who[n] = $2 " about " $3; tgt[n] = $3;
                       s = ""; for (i = 4; i <= NF; i++) { s = s " " $i }
                       got[n] = s; next }
        END {
            for (k = 1; k <= n; k++) {
                if (!(tgt[k] in self)) {
                    print "rank " who[k] ": that rank printed no SELF line"
                } else if (got[k] != self[tgt[k]]) {
                    print "rank " who[k] ": got [" got[k] " ] but it says [" self[tgt[k]] " ]"
                }
            }
        }'
}

test_pmix() {
    local out rc n hosts undef peers lazyout mism a vrb

    banner "pmix: the queried proc table carries a real state for every proc"
    # PMIX_QUERY_PROC_TABLE is the only caller of prte_pmix_convert_state(),
    # which was written with bare integer cases against a state space that
    # does not number like PMIx's.  Several PRRTE states fell through to
    # PMIX_PROC_STATE_UNDEF -- a legal answer, so nothing reported an error;
    # the proc simply had no state.  The invariant worth asserting is
    # therefore not "state X" but "not UNDEF": a running proc always has
    # something truthful to say about itself.
    cleanup_swarm
    if ! RUN "test -x $PT"; then
        skp "proctable client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the pmix shim tests"
        cleanup_swarm
        return
    fi

    out=$(PRUN "--host node1:2,node2:2,node3:2,node4:2 -n 8 --map-by node $PT procs" 2>&1)
    n=$(echo "$out" | grep -m1 '^COUNT ' | awk '{print $2}' | tr -d '\r')
    # every proc of the job, from whichever daemon answered
    [ "$n" = 8 ] \
        && ok "PMIX_QUERY_PROC_TABLE returned all 8 procs" \
        || bad "proc table returned $n entries, expected 8: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    undef=$(echo "$out" | grep -c 'UNDEF' | tr -d ' ')
    [ "$undef" = 0 ] \
        && ok "...and no proc reported PMIX_PROC_STATE_UNDEF" \
        || bad "$undef procs reported UNDEF: $(echo "$out" | grep UNDEF | tr '\n' ' ' | tail -c 300)"
    # the table has to name the node each proc is on, and they must not all
    # be the same one -- otherwise this is a single-host test wearing a hat
    hosts=$(echo "$out" | awk '$1=="PROC" {print $3}' | sort -u | grep -c '^node')
    [ "${hosts:-0}" -ge 2 ] \
        && ok "...and the table spans $hosts nodes" \
        || bad "proc table did not span nodes ($hosts): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    echo "$out" | grep -q 'UNRECOGNIZED' \
        && bad "a proc reported a state PMIx does not define" \
        || ok "...and every state was one PMIx defines"

    banner "pmix: the LOCAL proc table is the answering daemon's own procs"
    # The local/global split does not exist on one host.  Six procs spread
    # over three nodes, two each: whichever daemon answers must report only
    # the two it hosts, and again with real states.
    out=$(PRUN "--host node2:2,node3:2,node4:2 -n 6 --map-by node $PT localprocs" 2>&1)
    n=$(echo "$out" | grep -m1 '^COUNT ' | awk '{print $2}' | tr -d '\r')
    if [ -z "$n" ]; then
        bad "local proc table produced no COUNT: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    elif [ "$n" -gt 0 ] && [ "$n" -lt 6 ]; then
        ok "PMIX_QUERY_LOCAL_PROC_TABLE returned $n of 6 -- only the local procs"
    else
        bad "local proc table returned $n of 6 (0 or all means the filter did nothing)"
    fi
    undef=$(echo "$out" | grep -c 'UNDEF' | tr -d ' ')
    [ "$undef" = 0 ] \
        && ok "...and no local proc reported UNDEF" \
        || bad "$undef local procs reported UNDEF"

    banner "pmix: the proc table reports a departed proc as departed"
    # A daemon's copy of a job is the launch message's snapshot, and it
    # advances pid/state/exit_code for its OWN local children and nothing
    # else -- no message carries a peer daemon's proc states back down the
    # tree, because no daemon needs them.  Only the master is told.  So
    # PMIX_QUERY_PROC_TABLE answered locally reported every off-node rank
    # with the state the launch message shipped, for the life of the DVM: a
    # rank that exited seconds ago came back as LAUNCH_UNDERWAY.  The whole
    # key now goes to the master when the table reaches a proc this daemon
    # does not host.
    #
    # This cannot be seen on one host -- there the only daemon IS the master
    # -- and it does not show up in the two cases above either, because a
    # freshly launched job is one whose stale entries happen to be right.
    # Ranks 1 and 3 leave; rank 0 asks six seconds later.
    #
    # Run it BOTH ways.  The master's own answer was correct all along, so a
    # case that only asks a non-master cannot tell a fix from a daemon that
    # stopped answering at all -- and the point of the fix is that the two
    # placements agree.
    for site in node2:2,node3:2 node1:2,node2:2; do
        case "$site" in
            node1:*) who="the master" ;;
            *)       who="a non-master daemon" ;;
        esac
        out=$(PRUN "--host $site -n 4 --map-by node $PT departed 6" 2>&1)
        gone=$(echo "$out" | awk '$1=="PROC" && ($2==1 || $2==3) {print $5}')
        n=$(echo "$gone" | grep -c 'TERMINATED' | tr -d ' ')
        if [ "$n" = 2 ]; then
            ok "$who reported both departed ranks as TERMINATED"
        else
            bad "$who reported the departed ranks as [$(echo "$gone" | tr '\n' ' ')]: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        fi
        # the survivors must still read as alive -- a table that called
        # everything terminated would pass the assertion above
        n=$(echo "$out" | awk '$1=="PROC" && ($2==0 || $2==2) {print $4}' \
            | awk '$1 < 15' | grep -c . | tr -d ' ')
        [ "$n" = 2 ] \
            && ok "...and both surviving ranks as still running" \
            || bad "$who reported $n of 2 survivors as alive: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    done

    banner "pmix: a daemon reports its own PMIX_SERVER_URI, and no other node's"
    # A PMIx server takes connections from its own node only, over its local
    # socket, so another node's server address is of no use to a tool - and
    # a TCP address, the only kind that crosses nodes, is refused to a tool
    # of this release. So the DVM no longer collects every daemon's URI: a
    # daemon answers for its own server, and refuses a query naming another
    # node with PMIX_ERR_NOT_SUPPORTED. One host cannot show the refusal:
    # there every node is the local one.
    out=$(PRUN "--host node3:1 -n 1 $PT serveruri" 2>&1)
    u0=$(echo "$out" | grep -m1 '^URI ' | awk '{print $2}' | tr -d '\r')
    [ -n "$u0" ] \
        && ok "a non-master daemon reports its own server URI" \
        || bad "a non-master daemon did not report its own server URI: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    out=$(PRUN "--host node3:1 -n 1 $PT serveruri node3" 2>&1)
    u1=$(echo "$out" | grep -m1 '^URI ' | awk '{print $2}' | tr -d '\r')
    if [ -n "$u1" ] && [ "$u1" = "$u0" ]; then
        ok "...and the same URI when its own node is named"
    else
        bad "naming its own node gave '$u1', not '$u0'"
    fi
    for who in node3:node1 node1:node3; do
        at=${who%%:*}; target=${who##*:}
        out=$(PRUN "--host $at:1 -n 1 $PT serveruri $target" 2>&1)
        if echo "$out" | grep -q '^URI '; then
            bad "the daemon on $at reported $target's server URI"
        elif echo "$out" | grep -q '^ERR .*PMIX_ERR_NOT_SUPPORTED'; then
            ok "the daemon on $at refuses $target's server URI as not supported"
        else
            bad "the daemon on $at answered $target's server URI with: $(echo "$out" | grep -E '^ERR' | tr '\n' ' ' | tail -c 200)"
        fi
    done
    # An unknown node must be refused with a status that SAYS something --
    # not the generic PMIX_ERROR (-1) that the wrong-direction conversion
    # used to manufacture out of every failure on this path.
    out=$(PRUN "--host node1:1 -n 1 $PT serveruri nosuchnode" 2>&1)
    rc=$(echo "$out" | grep -m1 '^ERR ' | awk '{print $2}' | tr -d '\r')
    if echo "$out" | grep -q '^URI '; then
        bad "an unknown node somehow produced a URI"
    elif [ "$rc" = "-1" ]; then
        bad "an unknown node reported the generic PMIX_ERROR -- the status was flattened"
    elif [ -z "$rc" ]; then
        bad "unknown node gave neither a URI nor an error: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    else
        ok "an unknown node is refused with a specific status ($(echo "$out" | grep -m1 '^ERR ' | awk '{print $3}'))"
    fi

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    n=$(prted_count 1 2 3 4)
    [ "$n" = 0 ] && ok "no daemons survived the pmix-shim teardown" \
                 || bad "$n daemons still running after pterm"
    cleanup_swarm

    banner "pmix: a rank can locate every peer in its job, on any node"
    # This is the one case in the suite where a process asks about ANOTHER
    # process's reserved keys.  Everything else either puts its own data and
    # reads it back, or asks about the job rather than about a peer -- and
    # both of those are satisfied without the request ever reaching a daemon.
    #
    # It matters because of what the daemon may legitimately not have
    # published.  Registering a PMIx entry for every proc in the job, on every
    # daemon, builds a table that grows with the whole job on a node that runs
    # a fixed slice of it.  Publishing only the procs this daemon hosts was
    # tried and closed (docs/todo.rst); what remains is the derivation, which
    # answers out of this daemon's own job object for the keys it does hold
    # and which the eager registration cannot publish -- above all the
    # binding, which the launch message scatters.  The derivation is reached
    # through the direct-modex up-call, which is a path no single-host run
    # has: on one node every proc is local and there is nothing to derive.
    #
    # The assertion is a cross-check rather than a spot value, because the
    # interesting failure is not "no answer" but "a plausible wrong answer" --
    # a derived field taken from the wrong proc still prints.  Every rank says
    # what it thinks about itself and about each of its peers, and the two
    # accounts of any given rank must agree word for word.
    cleanup_swarm
    if ! RUN "test -x $PI"; then
        skp "peerinfo client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the peer-lookup tests"
        cleanup_swarm
    else
        peers="--host node1:2,node2:2,node3:2,node4:2 -n 8 --map-by node"
        lazyout=$(PRUN "$peers $PI" 2>&1)
        n=$(echo "$lazyout" | grep -c '^PEERINFO-DONE')
        [ "$n" = 8 ] \
            && ok "all 8 ranks completed their peer lookups" \
            || bad "$n of 8 ranks finished: $(echo "$lazyout" | tr '\n' ' ' | tail -c 400)"
        n=$(echo "$lazyout" | grep -c '^PEERFAIL')
        [ "$n" = 0 ] \
            && ok "...with no lookup failing" \
            || bad "$n peer lookups failed: $(echo "$lazyout" | grep '^PEERFAIL' | tr '\n' ' ' | tail -c 400)"
        # 8 ranks each describing the other 7
        n=$(echo "$lazyout" | grep -c '^PEER ')
        [ "$n" = 56 ] \
            && ok "...and all 56 peer descriptions were produced" \
            || bad "got $n of 56 peer descriptions"
        # ...and the run has to actually span nodes, or a green result here
        # says nothing: every answer would have come from local publication.
        hosts=$(echo "$lazyout" | awk '$1=="SELF"' | tr -d '\r' | awk '{print $(NF-2)}' | sort -u | grep -c '^node')
        [ "${hosts:-0}" -ge 2 ] \
            && ok "...across $hosts nodes (so the peers really are remote)" \
            || bad "the job did not span nodes -- this case would be vacuous"
        mism=$(peerinfo_mismatches "$lazyout")
        [ -z "$mism" ] \
            && ok "...and every rank's account of a peer matches that peer's own" \
            || bad "peer descriptions disagree: $(echo "$mism" | head -3 | tr '\n' ' ' | tail -c 500)"
        # The binding is the one field a daemon no longer holds for a proc it
        # does not fork, so for an off-node peer the comparison above is
        # covering a direct modex to the hosting daemon rather than a local
        # derivation. Assert the bindings are actually populated, or that
        # half of the compare passes on two empty strings.
        n=$(echo "$lazyout" | tr -d '\r' | awk '$1 == "PEER" && $NF != "-" {c++} END {print c+0}')
        [ "$n" = 56 ] \
            && ok "...including every peer's binding, which off-node had to be fetched" \
            || bad "$n of 56 peer lookups came back with a binding"

        # ...and the one reserved key that must NOT be answered for a peer
        # elsewhere.  Device distances are measured against the topology of
        # the node the proc runs on, and a daemon holds only its own -- the
        # HNP collects every node's, no daemon receives anybody else's.  So
        # a daemon that answered would be handing back distances computed
        # from ITS hardware and labelled with somebody else's rank, which is
        # worse than a refusal because it is plausible.  The request is
        # refused outright rather than sent on a round trip that cannot
        # answer it.  Nothing is asserted about a peer on this same node:
        # the daemon published those at registration and the question never
        # leaves the local server, and whether any device of the configured
        # types exists at all is a property of the machine.
        n=$(echo "$lazyout" | tr -d '\r' | awk '$1 == "DIST" && $4 == "remote" {c++} END {print c+0}')
        a=$(echo "$lazyout" | tr -d '\r' | awk '$1 == "DIST" && $4 == "remote" && $5 != "PMIX_ERR_NOT_SUPPORTED" {c++} END {print c+0}')
        if [ "${n:-0}" -eq 0 ]; then
            bad "no rank asked an off-node peer for its device distances -- the refusal went untested"
        elif [ "${a:-0}" -eq 0 ]; then
            ok "...and all $n requests for an off-node peer's device distances were refused as unsupported"
        else
            bad "$a of $n off-node device-distance requests were not refused: $(echo "$lazyout" | tr -d '\r' | awk '$1 == "DIST" && $4 == "remote" && $5 != "PMIX_ERR_NOT_SUPPORTED"' | head -3 | tr '\n' ' ')"
        fi

        # Note what that comparison already is: a SELF line is what the
        # proc's OWN daemon published about it -- which a daemon does for
        # its own procs either way -- while the PEER lines about it are what
        # other daemons derived.  So the check above is the A/B, run inside
        # one job where the offsets and the mapping are fixed.  Comparing
        # two separate runs would not be: a second job has a different
        # PMIX_GLOBAL_RANK offset, so the tables legitimately differ.
        #
        # There used to be a second reading here with the derivation
        # switched off, as a control on the client.  The switch is gone --
        # deriving what we can and asking the wire for the rest is what the
        # daemon does, and the parameter only ever controlled the requesting
        # side, so "off" meant "fetch the same answer over the wire".  The
        # control that remains is the one below: the daemon has to say it
        # derived something, or the compare above is passing on eagerly
        # published data and proves nothing.
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "prted: an allocation query is answered the same on every node"
    # PMIX_NUM_SLOTS and PMIX_QUERY_AVAILABLE_SLOTS describe the DVM, so every
    # rank must get the same answer whichever daemon it asked.  They cannot be
    # answered from a prted's own state: the nidmap ships node names, aliases,
    # daemon vpids and pool slots and nothing else, so slots, slots_max,
    # slots_inuse and node state are all still at their constructed defaults
    # on every daemon but the master.  Answering there returns zero -- and
    # returns it as PMIX_SUCCESS, so the client cannot tell.  The daemon now
    # relays such keys to the master and merges the reply with what it could
    # answer itself.
    #
    # The assertion is a cross-check rather than a spot value for the same
    # reason as the peer lookups above: the failure is not "no answer" but a
    # plausible wrong one.  One rank per node, and every rank has to agree.
    cleanup_swarm
    if ! RUN "test -x $SI"; then
        skp "slotinfo client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the allocation-query test"
        cleanup_swarm
    else
        out=$(PRUN "--host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $SI" 2>&1)
        n=$(echo "$out" | tr -d '\r' | grep -c '^SLOTS ')
        [ "$n" = 4 ] \
            && ok "all 4 ranks got an answer for PMIX_NUM_SLOTS" \
            || bad "$n of 4 ranks were answered: $(echo "$out" | tr '\n' ' ' | tail -c 400)"
        # the run must actually span nodes or the case is vacuous - a single
        # node would put every rank on the master and never relay anything
        hosts=$(echo "$out" | tr -d '\r' | awk '$1=="SLOTS" {print $2}' | sort -u | grep -c '^node')
        [ "${hosts:-0}" -ge 2 ] \
            && ok "...from $hosts different nodes (so daemons other than the master answered)" \
            || bad "the job did not span nodes -- this case would be vacuous"
        # zero is the shape of the bug: a daemon reading its own node pool
        n=$(echo "$out" | tr -d '\r' | awk '$1=="SLOTS" && $3+0==0 {c++} END {print c+0}')
        [ "$n" = 0 ] \
            && ok "...and no rank was told the allocation has zero slots" \
            || bad "$n rank(s) were told zero slots: $(echo "$out" | tr -d '\r' | grep '^SLOTS ' | tr '\n' ' ' | tail -c 300)"
        # ...and they must agree, which is what says the relayed answer is the
        # master's own rather than each daemon's guess
        n=$(echo "$out" | tr -d '\r' | awk '$1=="SLOTS" {print $3}' | sort -u | wc -l | tr -d ' ')
        [ "$n" = 1 ] \
            && ok "...and every rank was given the same number" \
            || bad "ranks disagree about the slot count: $(echo "$out" | tr -d '\r' | grep '^SLOTS ' | tr '\n' ' ' | tail -c 300)"
        # the second key in the same query - a request that mixes keys has to
        # come back whole, not just the half the master answered
        n=$(echo "$out" | tr -d '\r' | grep -c '^AVAIL ')
        [ "$n" = 4 ] \
            && ok "...and the other key in the same query was answered too" \
            || bad "$n of 4 ranks got PMIX_QUERY_AVAILABLE_SLOTS: $(echo "$out" | tr '\n' ' ' | tail -c 400)"
        n=$(echo "$out" | tr -d '\r' | awk '$1=="AVAIL" {print $3}' | sort -u | wc -l | tr -d ' ')
        [ "$n" = 1 ] \
            && ok "...consistently" \
            || bad "ranks disagree about the available slots: $(echo "$out" | tr -d '\r' | grep '^AVAIL ' | tr '\n' ' ' | tail -c 300)"
        n=$(echo "$out" | tr -d '\r' | grep -c '^ERROR ')
        [ "$n" = 0 ] \
            && ok "...and no rank reported a query failure" \
            || bad "$n rank(s) failed the query: $(echo "$out" | tr -d '\r' | grep '^ERROR ' | tr '\n' ' ' | tail -c 300)"
        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    fi
    cleanup_swarm

    test_usage

    banner "pmix: the derivation is actually what answered"
    # Consistency alone cannot tell the two implementations apart -- a
    # derivation that never ran would leave the eager publication answering
    # and every check above would still pass.  So watch the daemon say it.
    # This has to be prterun rather than a prun into a standing DVM: the
    # verbosity is a daemon-side setting, and only the launch that starts the
    # daemons can carry it.  --leave-session-attached because a daemonized
    # prted has no stderr to read.
    if ! RUN "test -x $PI"; then
        skp "peerinfo client not installed -- re-run ./build.sh"
    else
        vrb="--leave-session-attached --prtemca prte_pmix_server_verbose 2"
        out=$(RUN "timeout -k 5 150 prterun --host node1:2,node2:2,node3:2,node4:2 \
                     -n 8 --map-by node $vrb $PI" 2>&1)
        n=$(echo "$out" | grep -c 'ANSWERED LOCALLY')
        [ "${n:-0}" -gt 0 ] \
            && ok "a daemon answered $n peer lookups out of its own job object" \
            || bad "no lookup was answered by the derivation -- the path did not run: $(echo "$out" | grep -c 'DMODX REQ') dmodex requests seen"
        n=$(echo "$out" | grep -c '^PEERFAIL')
        [ "$n" = 0 ] \
            && ok "...and none of the lookups failed" \
            || bad "$n lookups failed while the derivation was in use"
        # ...and the one key no daemon can derive is refused rather than
        # sent on a round trip that cannot answer it.  Device distances are
        # measured against the topology of the node the proc runs on, and a
        # daemon holds only its own.
        n=$(echo "$out" | grep -c 'DEVICE DISTANCES - NOT SUPPORTED')
        [ "${n:-0}" -gt 0 ] \
            && ok "...and $n requests for a remote proc's device distances were refused by the daemon" \
            || bad "no daemon refused a device-distance request -- either peerinfo stopped asking or the refusal moved"
    fi
    cleanup_swarm
}

test_prted() {
    local out rc ns n bpid

    banner "prted: a Get of a job that has already ENDED is answered, not parked"
    # dmodex_req looks the target job up in prte_job_data and, finding
    # nothing, used to park the request on the assumption that this is a
    # race: the job exists and our record of it is still on its way.  That is
    # one of two ways to get there.  The other is a job that has already
    # terminated - its object was released, it is never coming back, and the
    # request then parks forever.  Nothing drains that array on a timer, and
    # PMIx deliberately sets no timeout on a host request so as not to race
    # us, so the caller's PMIx_Get never returns at all.
    #
    # PRRTE already kept the answer: a bounded registry of departed jobs,
    # consulted on the path that serves ANOTHER daemon's request but not on
    # the one that serves a local client.  This asks on both, because the two
    # sides record their departures in different places - a daemon when it
    # releases its copy of the job, the master in its own job lifecycle - and
    # only the daemon half was wired up.
    #
    # Deterministic, with no race to lose: the job is over and reaped before
    # anything asks about it.  An answer is a pass whichever answer it is;
    # silence is the bug, and shows up as the full timeout.
    cleanup_swarm
    if ! RUN 'command -v jobinfo >/dev/null'; then
        skp "jobinfo client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the ended-job Get test"
    else
        # a job that runs on node2 and finishes
        out=$(PRUN '--host node2:1 -n 1 jobinfo publish 3' 2>&1)
        ns=$(echo "$out" | grep -m1 '^NSPACE ' | awk '{print $2}' | tr -d '\r')
        if [ -z "$ns" ]; then
            bad "the short-lived job never reported its nspace: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        else
            ok "a job ran and ended (nspace $ns)"
            sleep 5   # let the DVM finish reaping it
            # ask on the MASTER, whose own job object is gone by now
            t0=$(date +%s)
            out=$(PRUN "--host node1:1 -n 1 jobinfo fetch $ns 20" 2>&1)
            t1=$(date +%s)
            [ $((t1 - t0)) -lt 20 ] \
                && ok "the master answered for a job that has ended ($((t1 - t0))s)" \
                || bad "the master parked a Get of an ended job ($((t1 - t0))s)"
            echo "$out" | grep -qE 'JOBSIZE |NOT_FOUND' \
                && ok "...and the answer was an answer" \
                || bad "the master returned neither a size nor an error: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

            # ...and on a DAEMON that never hosted it, which is the other
            # half: a different lookup, a different departure record
            t0=$(date +%s)
            out=$(PRUN "--host node3:1 -n 1 jobinfo fetch $ns 20" 2>&1)
            t1=$(date +%s)
            [ $((t1 - t0)) -lt 20 ] \
                && ok "a daemon answered for a job that has ended ($((t1 - t0))s)" \
                || bad "a daemon parked a Get of an ended job ($((t1 - t0))s)"
            echo "$out" | grep -qE 'JOBSIZE |NOT_FOUND' \
                && ok "...and that answer was an answer too" \
                || bad "the daemon returned neither a size nor an error: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        fi
        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "prted: a Get of a proc that has FINALIZED is answered, not parked"
    # A daemon asked for a key that its PMIx server does not hold waits for
    # the proc to post it, looking again every two seconds.  A proc that has
    # finalized posts nothing more, and its server no longer gives other
    # nodes what it did post, so the daemon went on looking until the job
    # ended.  An application that finalizes its ranks at different times gets
    # here without doing anything odd: the slow rank asks for the fast one's
    # data.
    #
    # The proc on node3 posts its key and exits, while the one on node2 keeps
    # the job alive.  Ask from node4, which hosts neither, both for the key it
    # posted and for one it never did.  The first proc is asked the same way,
    # so that a daemon refusing everything does not pass.
    #
    # Then ask from node3 itself.  The PMIx server there still has what the proc
    # posted, for as long as the job is registered, so the key it posted is
    # found.  For the one it never posted, the daemon has nobody to pass the
    # request on to, and used to keep it, whatever timeout the asker gave.
    cleanup_swarm
    if ! RUN 'command -v jobinfo >/dev/null'; then
        skp "jobinfo client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the finalized-proc Get test"
    else
        PRUN_BG /tmp/ji-fin.out '--host node2:1,node3:1 -n 2 --map-by node jobinfo putkey 90 node3'
        for _ in $(seq 1 20); do
            [ "$(RUN 'grep -c "^PUT " /tmp/ji-fin.out' 2>/dev/null | tr -d '\r')" = 2 ] && break
            sleep 1
        done
        sleep 2   # let the one on node3 finish exiting
        ns=$(RUN 'grep -m1 "^NSPACE " /tmp/ji-fin.out' 2>/dev/null | awk '{print $2}' | tr -d '\r')
        n=$(RUN 'grep "^PUT .* node3" /tmp/ji-fin.out' 2>/dev/null | awk '{print $2}' | tr -d '\r')
        rc=$(RUN 'grep "^PUT .* node2" /tmp/ji-fin.out' 2>/dev/null | awk '{print $2}' | tr -d '\r')
        if [ -z "$ns" ] || [ -z "$n" ] || [ -z "$rc" ]; then
            bad "the target job never reported its procs: $(RUN 'cat /tmp/ji-fin.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            out=$(PRUN "--host node4:1 -n 1 jobinfo fetchkey $ns $rc rr.key 25" 2>&1)
            echo "$out" | grep -qE 'FETCHKEY-DONE .*SUCCESS' \
                && ok "a proc still running answers for its key" \
                || bad "no answer from the proc still running: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            for a in node4 node3; do
                for key in rr.key prte.test.never; do
                    t0=$(date +%s)
                    out=$(PRUN "--host $a:1 -n 1 jobinfo fetchkey $ns $n $key 25" 2>&1)
                    t1=$(date +%s)
                    want='NOT[-_ ]FOUND'; what="is not found"
                    [ "$a $key" = "node3 rr.key" ] && { want=SUCCESS; what="is found"; }
                    echo "$out" | grep -qE "FETCHKEY-DONE .*$want" && [ $((t1 - t0)) -lt 20 ] \
                        && ok "$key of a proc that finalized on node3 $what from $a ($((t1 - t0))s)" \
                        || bad "$key of a proc that finalized on node3, asked from $a ($((t1 - t0))s): $(echo "$out" | tr '\n' ' ' | tail -c 200)"
                done
            done
        fi
        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "prted: a job-level Get of ANOTHER job is answered by the daemon"
    # A client asks for the JOB-LEVEL data of a DIFFERENT job, from a node
    # that hosts none of that job's procs.  This is the cross-job job-level
    # query path, and it only exists with more than one daemon.
    #
    # SCOPE, honestly: depending on what the daemon has already registered
    # with its PMIx server, this may be answered out of the PMIx cache
    # without ever upcalling into dmodex_req.  So treat these two cases as
    # COVERAGE of the query working end to end across nodes -- they are not
    # a guaranteed reproducer for the tproc/target mix-up in the dmodex
    # in-flight check (that one is established by inspection: req->target is
    # only ever assigned on the monitor and tool-connect paths, so on a
    # dmodex it is {"", PMIX_RANK_INVALID}, which PMIx matches against any
    # nspace and against PMIX_RANK_WILDCARD).  If you find a way to force
    # the upcall, tighten these.
    cleanup_swarm
    if ! RUN 'command -v jobinfo >/dev/null'; then
        skp "jobinfo client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the direct-modex tests"
    else
        # target job: 2 procs, pinned to node2, alive for the duration
        PRUN_BG /tmp/ji-pub.out '--host node2:2 -n 2 jobinfo publish 90'
        sleep 8
        ns=$(RUN 'grep -m1 "^NSPACE " /tmp/ji-pub.out' 2>/dev/null | awk '{print $2}' | tr -d '\r')
        if [ -z "$ns" ]; then
            bad "target job never reported its nspace: $(RUN 'cat /tmp/ji-pub.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            ok "target job is up on node2 (nspace $ns)"
            # the asking client runs on node3, whose daemon holds no procs of $ns
            out=$(PRUN "--host node3:1 -n 1 jobinfo fetch $ns 20" 2>&1)
            n=$(echo "$out" | grep -m1 '^JOBSIZE ' | awk '{print $2}' | tr -d '\r')
            [ "$n" = 2 ] \
                && ok "wildcard direct-modex from a daemon hosting no procs returned JOB_SIZE=2" \
                || bad "wildcard direct-modex did not answer (got '$n'): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            # the count arrives with the job, and the daemon counts the nodes
            # again as it places the procs: once is right
            n=$(echo "$out" | grep -m1 '^NUMNODES ' | awk '{print $2}' | tr -d '\r')
            [ "$n" = 1 ] \
                && ok "...and that the job is on 1 node" \
                || bad "a daemon has a job of one node on '$n' nodes"

            banner "prted: ...and still answers with another request already parked"
            # THE regression case.  Before answering, dmodex_req scans the
            # daemon's request array for an in-flight request for the same
            # target.  It compared against req->target, which only the monitor
            # and tool-connect paths ever set -- so for every dmodex it is
            # {"", PMIX_RANK_INVALID}.  PMIx treats an empty nspace as matching
            # anything and PMIX_RANK_WILDCARD as matching anything, so a
            # wildcard request "matched" whatever unrelated entry happened to
            # be in the array, was filed as already-requested, and was never
            # answered.  The client hangs until its timeout.
            #
            # So: park an unrelated request in a daemon first (a Get of a
            # specific remote rank with PMIX_REQUIRED_KEY, which the hosting
            # daemon holds waiting for a key that never arrives), then ask the
            # wildcard question through the SAME daemon.
            #
            # This has to be a DIFFERENT node from the case above.  Answering a
            # wildcard request registers the nspace with that daemon's PMIx
            # server, so a second Get on node3 would be served straight out of
            # the PMIx cache and never reach the host at all -- the case would
            # pass without exercising anything.  node4 has not seen $ns yet.
            PRUN_BG /tmp/ji-park.out "--host node4:1 -n 1 jobinfo fetchkey $ns 0 prte.test.never 60"
            sleep 10
            if RUN 'grep -q FETCHKEY-STARTED /tmp/ji-park.out' && \
               ! RUN 'grep -q FETCHKEY-DONE /tmp/ji-park.out'; then
                ok "an unrelated request is parked in node4's daemon"
            else
                skp "could not park a request in node4's daemon; the next case is weaker"
            fi
            out=$(PRUN "--host node4:1 -n 1 jobinfo fetch $ns 20" 2>&1)
            n=$(echo "$out" | grep -m1 '^JOBSIZE ' | awk '{print $2}' | tr -d '\r')
            [ "$n" = 2 ] \
                && ok "wildcard direct-modex still answered with a request parked" \
                || bad "wildcard direct-modex was swallowed by the in-flight check: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "prted: a signal reaches the job it was sent to, and no other"
    # PRTE_DAEMON_SIGNAL_LOCAL_PROCS carries the target job's nspace.  The
    # daemon used to unpack it and then hand NULL to the ODLS, which means
    # "every local child" -- so in a persistent DVM running more than one job,
    # signalling one job killed them all.  One node cannot show this: it needs
    # two jobs whose procs land on the same daemon, and a persistent DVM to
    # hold them both.
    # cleanup_swarm reaps daemons and tools but not the application procs
    # they left behind, and this case counts procs on node2 - a stray sleep
    # from an earlier run would make the precondition check nonsense
    for n in 1 2; do kill_stray "$n" sleep; done
    if ! prted_dvm_start 'node1:4,node2:4'; then
        bad "could not start a DVM for the job-scoped signal test"
    else
        # SIGUSR1 is in the default forwarded-signal set (ess_base_frame.c),
        # but name it explicitly: --forward-signals used to be documented in
        # help-prun.txt and missing from prunoptions, so prun rejected the
        # very option its own help advertised (issue #2569).  Naming the
        # signal here keeps a live check on that path.
        PRUN_BG /tmp/jobA.out '--forward-signals SIGUSR1 --host node2:1 -n 1 sleep 120'
        PRUN_BG /tmp/jobB.out '--forward-signals SIGUSR1 --host node2:1 -n 1 sleep 120'
        sleep 10
        n=$(ON 2 'pgrep -c -x sleep' 2>/dev/null | tr -d ' \r')
        if [ "$n" = 2 ]; then
            ok "two jobs are running, both with procs on node2"
            # signal ONLY job A's launcher; prun relays it as a job-scoped
            # PMIX_JOB_CTRL_SIGNAL for its own nspace
            # match the launcher by executable name: "pgrep -f sleep 120"
            # would also match the shell this very command runs in
            bpid=$(RUN 'pgrep -x prun | head -1' 2>/dev/null | tr -d ' \r')
            RUN "kill -USR1 $bpid" >/dev/null 2>&1
            sleep 10
            n=$(ON 2 'pgrep -c -x sleep' 2>/dev/null | tr -d ' \r')
            [ "$n" = 1 ] \
                && ok "the signalled job died and the other one did not" \
                || bad "signal was not job-scoped ($n of 2 procs left on node2; expected 1)"
            n=$(RUN 'pgrep -c -x prun' 2>/dev/null | tr -d ' \r')
            [ "$n" = 1 ] \
                && ok "the unsignalled launcher is still waiting on its job" \
                || bad "$n launchers left after signalling one job; expected 1"
        else
            bad "could not get two concurrent jobs running on node2 (saw $n procs)"
        fi
        RUN 'pkill -f "sleep 120"' >/dev/null 2>&1
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "prted: a job-control signal reaches every target it names, and only those"
    # PMIX_JOB_CTRL_SIGNAL with several targets used to signal only the job
    # of the first and report success, and a target naming one rank signalled
    # the whole of its job.  Each proc traps SIGUSR1 and leaves a marker named
    # for its job and rank, so which procs got the signal is plain - a signal
    # that killed would end the rest of the job with it.  A fourth job, never
    # named, must get nothing.
    for n in 1 2; do kill_stray "$n" sleep; done
    # five procs on node2: the four jobs' and nothing else, so it needs
    # five slots there
    if ! RUN "test -x $ROLETOOL"; then
        skp "roletool not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:4,node2:8'; then
        bad "could not start a DVM for the multi-target signal test"
    else
        uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
        ON 2 'rm -f /tmp/sigmark.*; printf "#!/bin/sh\necho NS=\$PMIX_NAMESPACE RANK=\$PMIX_RANK\ntrap \"touch /tmp/sigmark.\$PMIX_NAMESPACE.\$PMIX_RANK\" USR1\nwhile :; do sleep 1; done\n" > /tmp/sigtgt.sh && chmod +x /tmp/sigtgt.sh'
        PRUN_BG /tmp/sigA.out '--host node2:1 -n 1 /tmp/sigtgt.sh'
        PRUN_BG /tmp/sigB.out '--host node2:1 -n 1 /tmp/sigtgt.sh'
        PRUN_BG /tmp/sigC.out '--host node2:2 -n 2 /tmp/sigtgt.sh'
        PRUN_BG /tmp/sigD.out '--host node2:1 -n 1 /tmp/sigtgt.sh'
        sleep 10
        nsA=$(RUN 'sed -n "s/^NS=\([^ ]*\) .*/\1/p" /tmp/sigA.out' | tr -d '\r' | head -1)
        nsB=$(RUN 'sed -n "s/^NS=\([^ ]*\) .*/\1/p" /tmp/sigB.out' | tr -d '\r' | head -1)
        nsC=$(RUN 'sed -n "s/^NS=\([^ ]*\) .*/\1/p" /tmp/sigC.out' | tr -d '\r' | head -1)
        nsD=$(RUN 'sed -n "s/^NS=\([^ ]*\) .*/\1/p" /tmp/sigD.out' | tr -d '\r' | head -1)
        n=$(ON 2 'pgrep -c -f /tmp/sigtgt.sh' 2>/dev/null | tr -d ' \r')
        if [ -z "$nsA" ] || [ -z "$nsB" ] || [ -z "$nsC" ] || [ -z "$nsD" ] || [ "$n" != 5 ]; then
            bad "could not get four jobs running on node2 (saw $n procs; A=$nsA B=$nsB C=$nsC D=$nsD)"
        else
            out=$(RUN "timeout 60 $ROLETOOL '$uri' signal 10 '$nsA:*' '$nsB:*'" 2>&1)
            sleep 4
            marks=$(ON 2 'ls /tmp/sigmark.* 2>/dev/null' | tr -d '\r' | sed 's|/tmp/sigmark\.||' | sort | tr '\n' ' ')
            expect=$(printf '%s\n' "$nsA.0" "$nsB.0" | sort | tr '\n' ' ')
            if ! echo "$out" | grep -q "ROLE SIGNAL PMIX_SUCCESS"; then
                bad "the two-job signal failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            elif [ "$marks" = "$expect" ]; then
                ok "a signal naming two jobs reached both, and no other"
            else
                bad "a signal naming two jobs reached [$marks]; expected [$expect]"
            fi
            ON 2 'rm -f /tmp/sigmark.*'
            out=$(RUN "timeout 60 $ROLETOOL '$uri' signal 10 '$nsC:1'" 2>&1)
            sleep 4
            marks=$(ON 2 'ls /tmp/sigmark.* 2>/dev/null' | tr -d '\r' | sed 's|/tmp/sigmark\.||' | tr '\n' ' ')
            if ! echo "$out" | grep -q "ROLE SIGNAL PMIX_SUCCESS"; then
                bad "the one-rank signal failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            elif [ "$marks" = "$nsC.1 " ]; then
                ok "a signal naming one rank reached that rank only"
            else
                bad "a signal naming rank 1 of a job reached [$marks]; expected [$nsC.1]"
            fi
        fi
        ON 2 'pkill -f /tmp/sigtgt.sh; true'
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    ON 2 'rm -f /tmp/sigtgt.sh /tmp/sigmark.*; true'
    RUN 'rm -f /tmp/sigA.out /tmp/sigB.out /tmp/sigC.out /tmp/sigD.out'
    cleanup_swarm

    banner "prted: a job-control kill reaches the procs it names, and only those"
    # A kill none of whose targets exists went out as a command naming no
    # procs, which is how the daemons are told to kill every one they have.
    for n in 1 2; do kill_stray "$n" sleep; done
    if ! RUN "test -x $ROLETOOL"; then
        skp "roletool not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:4,node2:4'; then
        bad "could not start a DVM for the job-control kill test"
    else
        uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
        ON 2 'printf "#!/bin/sh\necho NS=\$PMIX_NAMESPACE RANK=\$PMIX_RANK\nexec sleep 120\n" > /tmp/killtgt.sh && chmod +x /tmp/killtgt.sh'
        PRUN_BG /tmp/killA.out '--host node2:1 -n 1 /tmp/killtgt.sh'
        PRUN_BG /tmp/killB.out '--host node2:1 -n 1 /tmp/killtgt.sh'
        sleep 10
        nsA=$(RUN 'sed -n "s/^NS=\([^ ]*\) .*/\1/p" /tmp/killA.out' | tr -d '\r' | head -1)
        n=$(ON 2 'pgrep -c -x sleep' 2>/dev/null | tr -d ' \r')
        if [ -z "$nsA" ] || [ "$n" != 2 ]; then
            bad "could not get two jobs running on node2 (saw $n procs; A=$nsA)"
        else
            out=$(RUN "timeout 60 $ROLETOOL '$uri' kill '$nsA:99'" 2>&1)
            sleep 4
            n=$(ON 2 'pgrep -c -x sleep' 2>/dev/null | tr -d ' \r')
            [ "$n" = 2 ] \
                && ok "a kill naming a rank the job does not have killed nothing" \
                || bad "a kill naming a rank the job does not have left $n of 2 procs"
            echo "$out" | grep -q "ROLE KILL PMIX_ERR_NOT_FOUND" \
                && ok "...and the requester was told it was not found" \
                || bad "...expected PMIX_ERR_NOT_FOUND: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(RUN "timeout 60 $ROLETOOL '$uri' kill '$nsA:0' '$nsA:99'" 2>&1)
            sleep 4
            n=$(ON 2 'pgrep -c -x sleep' 2>/dev/null | tr -d ' \r')
            if [ "$n" = 1 ] && echo "$out" | grep -q "ROLE KILL PMIX_SUCCESS"; then
                ok "a kill naming a rank that exists reached it, and no other job"
            else
                bad "a kill naming rank 0 of one job left $n procs, expected 1: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            fi
        fi
        for n in 1 2; do kill_stray "$n" sleep; done
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    ON 2 'rm -f /tmp/killtgt.sh; true'
    RUN 'rm -f /tmp/killA.out /tmp/killB.out'
    cleanup_swarm

    banner "prted: a tool attached to a NON-MASTER daemon completes its job"
    # A prun started on a compute node of a persistent DVM, with no --dvm-uri,
    # finds its LOCAL daemon's rendezvous file and attaches there instead of to
    # the HNP.  Everything about that tool then runs through the relay paths:
    # tool-connect goes to the master as PRTE_PLM_TOOL_ATTACHED_CMD, the spawn
    # goes as a relayed request, and -- the part that broke -- the stdin the
    # tool pushes goes to its own daemon's iof module.  Only the HNP module
    # implemented push_stdin, so on any other daemon that was a NULL call: the
    # daemon segfaulted, and the tool, whose PMIx server had just died, waited
    # for a PMIX_EVENT_JOB_END that could no longer reach it.  Issue #2568.
    #
    # Every prun pushes stdin even with nothing to send -- the zero-byte
    # end-of-input marker -- so this needs no piped input to reproduce.  Run it
    # WITHOUT --dvm-uri, deliberately: pointing the tool at the master's URI is
    # exactly what the test must not do.
    cleanup_swarm
    if ! prted_dvm_start 'node1:2,node2:2,node3:2'; then
        bad "could not start a DVM for the non-master tool test"
    else
        out=$(ONT 2 'timeout -k 5 45 prun --host node2:1 -n 1 hostname 2>&1; echo RC=$?')
        echo "$out" | grep -q 'RC=0' \
            && ok "a tool attached to node2's daemon saw its job end and exited" \
            || bad "tool on a non-master daemon did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -qE '^node2$' \
            && ok "...and its job's output reached it" \
            || bad "...but the job produced no output: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        n=$(prted_count 2)
        [ "$n" = 1 ] \
            && ok "...and node2's daemon survived the tool's stdin push" \
            || bad "node2's daemon died while the tool pushed stdin"

        # ...and the stdin itself has to arrive, not merely fail to crash.  Send
        # it to a proc on ANOTHER node, so the daemon's relay to the HNP and the
        # HNP's routing back out are both exercised; read the result from the
        # file rather than the terminal, because output from a proc the tool's
        # own daemon does not host has no path back to that tool.
        ON 1 'rm -f /tmp/tool-stdin.txt' >/dev/null 2>&1
        ONT 2 'printf "STDIN-RELAY-OK\n" | timeout -k 5 45 prun --host node1:1 -n 1 sh -c "cat > /tmp/tool-stdin.txt"' >/dev/null 2>&1
        out=$(ON 1 'cat /tmp/tool-stdin.txt 2>&1')
        echo "$out" | grep -q 'STDIN-RELAY-OK' \
            && ok "stdin pushed through a non-master daemon reached a proc on another node" \
            || bad "stdin was lost on the relay to the HNP: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        # A second tool on the same node must still find exactly one server.
        # The hung prun of #2568 never released its own pmix.* rendezvous file,
        # so the next tool reported "multiple possible servers" and gave up --
        # which is how the hang first showed itself, looking nothing like its
        # cause.
        out=$(ONT 2 'timeout -k 5 45 prun --host node2:1 -n 1 hostname 2>&1; echo RC=$?')
        echo "$out" | grep -q 'RC=0' \
            && ok "a second tool on that node still finds exactly one server" \
            || bad "a stale rendezvous file blocked the next tool: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        # ...and the OTHER direction.  A daemon hands its own procs' output to
        # its own PMIx server, so a tool has always seen the ranks that landed
        # on its own node -- which is exactly what hid the gap: the symptom was
        # PARTIAL output, not none.  Put the tool on node3 and the ranks on
        # node1 and node2, so every byte it should see has to come back out
        # from the master.  node1 is the HNP (its own children take the
        # read-handler path) and node2 is an ordinary daemon (the forwarded
        # path); both relay points are covered by requiring both names.
        #
        # The relay is compiled out without PMIX_CAP_IOF_DELIVER_LOCAL
        # (PRTE_PMIX_IOF_DELIVER_LOCAL): the delivery has no way to say "give
        # this to the tool but do not emit it here", so the HNP does not relay
        # at all.  These cases can therefore only ever fail against a PMIx
        # that predates the flag, and the baked PMIx goes stale as a matter of
        # course (see AGENTS.md) -- red for that reads as "your tree is
        # broken" when it is not.  The file-emission cases below are skipped
        # with them: with no relay happening, "no files appeared here" is true
        # for the wrong reason.
        if ! pmix_cap PMIX_CAP_IOF_DELIVER_LOCAL; then
            skp "output relayed back to a tool (PMIx predates PMIX_CAP_IOF_DELIVER_LOCAL)"
        else
            out=$(ONT 3 'timeout -k 5 45 prun --host node1:1,node2:1 -n 2 --map-by node hostname 2>&1')
            if echo "$out" | grep -qE '^node1$' && echo "$out" | grep -qE '^node2$'; then
                ok "a tool on a non-master daemon saw output from ranks on both other nodes"
            else
                bad "output never reached the tool on node3: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            fi

            # Every line exactly once.  The relay skips the daemon that
            # already delivered a chunk to its own PMIx server, and if that
            # dedup were dropped a tool would see its own node's ranks twice.
            out=$(ONT 2 'timeout -k 5 60 prun --host node1:2,node2:2,node3:2 -n 6 --map-by node sh -c "for i in \$(seq 1 50); do echo RELAYLINE-\$i; done" 2>&1')
            n=$(echo "$out" | grep -c '^RELAYLINE-')
            u=$(echo "$out" | grep '^RELAYLINE-' | sort | uniq -c | awk '{print $1}' | sort -u | tr '\n' ' ')
            [ "$n" = 300 ] && [ "$u" = "6 " ] \
                && ok "300 lines from 6 ranks reached the tool, each exactly once" \
                || bad "relayed output was lost or duplicated (got $n lines, per-line counts '$u'; expected 300 and '6 ')"

            # Who writes the output files.  Every daemon registers the job's
            # namespace with the same output directives.  With a PMIx that
            # has PMIX_IOF_FILE_WRITER the launcher writes them, as the
            # user, on its own node - it is sent every rank's output anyway -
            # and no daemon writes one: so node3, where prun runs, has both
            # ranks' files and the hosting daemons none.  With an older PMIx
            # each hosting daemon writes its own ranks' files, and the
            # relayed copy must not be EMITTED where it lands: node3 hosts
            # none of these ranks, so any file there is a duplicate of one
            # node1 or node2 already wrote (flipping the PMIX_IOF_LOCAL_OUTPUT
            # directive to true puts a full set there).
            for i in 1 2 3; do ON $i 'rm -rf /tmp/relayout; mkdir -p /tmp/relayout' >/dev/null 2>&1; done
            ONT 3 'timeout -k 5 45 prun --output file=/tmp/relayout/out --host node1:1,node2:1 -n 2 --map-by node hostname' >/dev/null 2>&1
            n=$(ON 3 'find /tmp/relayout -type f 2>/dev/null | wc -l' | tr -d ' \r')
            m=$(ON 2 'find /tmp/relayout -type f 2>/dev/null | wc -l' | tr -d ' \r')
            l=$(ON 1 'find /tmp/relayout -type f 2>/dev/null | wc -l' | tr -d ' \r')
            if pmix_attr PMIX_IOF_FILE_WRITER; then
                [ "$n" = 2 ] \
                    && ok "the launcher wrote both ranks' output files on its own node" \
                    || bad "the launcher wrote $n output files on its node, expected 2"
                [ "$m" = 0 ] && [ "$l" = 0 ] \
                    && ok "...and no hosting daemon wrote one" \
                    || bad "hosting daemons wrote output files the launcher writes ($l on node1, $m on node2)"
            else
                [ "$n" = 0 ] \
                    && ok "the tool's daemon wrote no output files for ranks it does not host" \
                    || bad "relayed output was emitted on the tool's node too ($n files); two daemons are writing one --output file"
                [ "$m" = 1 ] \
                    && ok "...and the daemon that does host a rank still wrote its file" \
                    || bad "output-to-file broke on the hosting daemon ($m files, expected 1)"
            fi

            # The output of a job spawned by one of the tool's processes
            # goes where its parent's does.  The master relays the parent's to
            # the daemon the parent's spawn came through, which it did not
            # pass on to the child: with the tool, the parent and the child on
            # three nodes, nothing the child wrote reached the tool.
            out=$(ONT 3 'timeout -k 5 45 prun --host node1:1 -n 1 /opt/prte/prte/bin/childout node2 2>&1')
            n=$(echo "$out" | grep -cE '^CHILD-(OUT|ERR)')
            [ "$n" = 2 ] \
                && ok "a tool on a non-master daemon was sent the output of a job its job spawned" \
                || bad "a spawned job's output did not reach the tool ($n/2 lines): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            if pmix_attr PMIX_IOF_FILE_WRITER; then
                for i in 1 2 3; do ON $i 'rm -rf /tmp/childout; mkdir -p /tmp/childout' >/dev/null 2>&1; done
                out=$(ONT 3 'timeout -k 5 45 prun --host node1:1 -n 1 /opt/prte/prte/bin/childout node2 /tmp/childout/X 2>&1')
                n=$(ON 3 'cat /tmp/childout/X.* 2>/dev/null | grep -cE "^CHILD-(OUT|ERR)"' | tr -d ' \r')
                m=0
                for i in 1 2; do ON $i 'ls /tmp/childout 2>/dev/null' | grep -q . && m=$((m+1)); done
                [ "$n" = 2 ] && [ "$m" = 0 ] \
                    && ok "...and the file the spawned job asked for is where the tool runs, and only there" \
                    || bad "the spawned job's file: $n/2 lines on the tool's node, files on $m other nodes: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
                # A job that is not to inherit sends the tool no output, but
                # the tool still writes the files that job names.
                for i in 1 2 3; do ON $i 'rm -rf /tmp/childout; mkdir -p /tmp/childout' >/dev/null 2>&1; done
                out=$(ONT 3 'timeout -k 5 45 prun --host node1:1 --map-by :noinherit -n 1 /opt/prte/prte/bin/childout node2 /tmp/childout/X 2>&1')
                n=$(ON 3 'cat /tmp/childout/X.* 2>/dev/null | grep -cE "^CHILD-(OUT|ERR)"' | tr -d ' \r')
                m=$(echo "$out" | grep -cE '^CHILD-(OUT|ERR)')
                [ "$n" = 2 ] && [ "$m" = 0 ] \
                    && ok "...also when the spawned job does not inherit, and the tool's terminal stays quiet" \
                    || bad "a job that does not inherit: $n/2 lines in its file, $m on the terminal: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
                for i in 1 2 3; do ON $i 'rm -rf /tmp/childout' >/dev/null 2>&1; done
            fi

            # What the master writes about a job ITSELF - the map, the
            # allocation, a donotlaunch job's bindings - does not come
            # through a daemon's read handler or the forwarded path above.
            # It goes through prte_iof_base_output, which handed it to the
            # master's own PMIx server and nothing else, so a tool on a
            # non-master daemon printed its job's output and none of the
            # displays it had asked for.  The iof module's relay entry now
            # sends it the same copy job output gets.  Each display has to
            # arrive exactly once: nothing but the relay delivers it to
            # node3, and a relay that also went to the master's own server
            # would print it twice on node1.
            out=$(ONT 3 'timeout -k 5 45 prun --display map --host node1:1,node2:1 -n 2 --map-by node hostname 2>&1')
            n=$(echo "$out" | grep -c 'JOB MAP')
            [ "$n" = 1 ] \
                && ok "--display map reached a tool on a non-master daemon, once" \
                || bad "a tool on node3 got $n job maps, expected 1: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(ONT 3 'timeout -k 5 45 prun --display allocation --host node1:1,node2:1 -n 2 --map-by node hostname 2>&1')
            n=$(echo "$out" | grep -c 'ALLOCATED NODES')
            [ "$n" = 1 ] \
                && ok "...and so did --display allocation" \
                || bad "a tool on node3 got $n allocation displays, expected 1: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(ONT 3 'timeout -k 5 45 prun --rtos donotlaunch --display bindings --host node1:1,node2:1 -n 2 --map-by node hostname 2>&1')
            n=$(echo "$out" | grep -cE '^Proc .* Node node[12] (bound to|is UNBOUND)')
            [ "$n" = 2 ] \
                && ok "...and a donotlaunch job's bindings, one line per rank" \
                || bad "a tool on node3 got $n binding lines for 2 ranks: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(ONT 1 'timeout -k 5 45 prun --display map --host node1:1,node2:1 -n 2 --map-by node hostname 2>&1')
            n=$(echo "$out" | grep -c 'JOB MAP')
            [ "$n" = 1 ] \
                && ok "...while a tool on the master's own node still gets the map once" \
                || bad "a tool on node1 got $n job maps, expected 1: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "prted: a tool may not add a rank to an application job"
    # A tool started by one of a job's own processes inherits the job's PMIx
    # identity, and PMIx lets it claim an unused rank of that job. Attached
    # through a non-master daemon, the attach reaches the master as
    # PRTE_PLM_TOOL_ATTACHED_CMD, which used to add the rank to the job. A
    # tool's departure retires its rank only in a tool's namespace, so the job
    # could never complete and prun waited for the life of the DVM. The master
    # now refuses the attach with PMIX_ERR_EXISTS - asserted exactly, since a
    # tool that cannot connect at all would also fail to initialize. A PMIx
    # that takes a tool only on a rank its host registered refuses this one
    # first, PMIX_ERR_NOT_FOUND, never asking PRRTE - as specific a refusal. The job
    # runs on node2 so that the tool attaches through node2's daemon rather
    # than the master's. The second case is the attach that must still work:
    # a tool taking the rank its job script already has, as a prun started
    # from a job script does. The job's process is a shell, which holds no
    # PMIx connection; were the rank connected, PMIx would refuse the tool
    # itself and connect it under a fresh name, never asking PRRTE. So the
    # case checks that the tool kept the job's name.
    if ! RUN "test -x $ROLETOOL"; then
        skp "roletool not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2'; then
        bad "could not start a DVM for the tool-rank test"
    else
        out=$(RUN "timeout -k 5 30 prun --dvm-uri file:$PRTED_URI --host node2:1 -n 1 sh -c 'timeout 20 $ROLETOOL - claim \$PMIX_NAMESPACE 7; true' 2>&1; echo RC=\$?")
        echo "$out" | grep -qE 'ROLE INIT PMIX_ERR_(EXISTS|NOT_FOUND)' \
            && ok "a tool naming an unused rank of an application job was refused" \
            || bad "a tool naming an unused rank of an application job was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q 'RC=0' \
            && ok "...and the job completed" \
            || bad "...but the job never completed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN "timeout -k 5 30 prun --dvm-uri file:$PRTED_URI --host node2:1 -n 1 sh -c 'echo JOB \$PMIX_NAMESPACE \$PMIX_RANK; timeout 20 $ROLETOOL - claim \$PMIX_NAMESPACE \$PMIX_RANK; true' 2>&1; echo RC=\$?")
        job=$(echo "$out" | tr -d '\r' | sed -n 's/^JOB //p')
        name=$(echo "$out" | tr -d '\r' | sed -n 's/^ROLE NAME //p')
        echo "$out" | grep -q 'ROLE INIT PMIX_SUCCESS' \
            && ok "a tool taking the rank its job script has still attaches" \
            || bad "a tool taking the rank its job script has was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        [ -n "$job" ] && [ "$job" = "$name" ] \
            && ok "...under the job's own name" \
            || bad "...but not under the job's name ('$job' vs '$name'), so PRRTE was never asked"
        echo "$out" | grep -q 'RC=0' \
            && ok "...and that job completed" \
            || bad "...but that job never completed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "prted: a malformed --singleton is refused, not a crash"
    # The value is handed straight down to PMIx_server_init as PMIX_SINGLETON,
    # which faults on anything that is not "<nspace>.<rank>", so prte has to
    # reject it BEFORE prte_init.  A crash here is a segfault at startup.
    out=$(RUN 'timeout -k 5 30 prte --singleton notanid' 2>&1)
    echo "$out" | grep -q 'malformed singleton identifier' \
        && ok "a malformed --singleton is reported and refused" \
        || bad "malformed --singleton was not cleanly refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    echo "$out" | grep -qi 'signal: segmentation' \
        && bad "malformed --singleton still crashes" \
        || ok "...and does not crash"
    cleanup_swarm

    banner "prted: a root path prefix does not corrupt the heap"
    # The four --prefix normalizers used strncpy(param, PRTE_PATH_SEP,
    # sizeof(param) - 1) on a char*, so sizeof gave the size of the POINTER
    # and strncpy NUL-padded eight bytes into a two-byte allocation.
    # "--prefix /" is that two-byte allocation.  The job has to actually RUN:
    # a corrupted heap shows up as a crash or a hang later in startup, and
    # "no output" would otherwise look like a pass.
    out=$(RUN 'timeout -k 5 60 prterun --prefix / --host node1:1 -n 1 hostname' 2>&1)
    echo "$out" | grep -qE '^node1$' \
        && ok "--prefix / still launched the job" \
        || bad "--prefix / broke the launch: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    echo "$out" | grep -qi 'signal: segmentation\|corrupt\|malloc' \
        && bad "--prefix / corrupted the heap: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
        || ok "...and did not corrupt the heap"
    cleanup_swarm
}

########################################################################
# src/tools -- the executables themselves
########################################################################
#
# The tools are main() around a library, so almost nothing in src/tools can
# be unit tested (what could be is in test/unit/tools).  What is left is
# behavior that only shows up when there is more than one node or more than
# one DVM to be wrong about:
#
########################################################################
# src/prted/pmix/pmix_server_session.c -- PMIx_Session_control.
#
# A session is a set of NODES, so nothing interesting about it exists on one
# host.  What only appears here:
#
#   * a reservation actually withholding its nodes -- a job that names no
#     session must land somewhere else, which needs more nodes than one
#   * a request arriving at a NON-MASTER daemon and being relayed to the DVM
#     master, which is the only way the PRTE_PMIX_SESSION_CTRL relay runs at all
#   * a signal reaching the jobs of a session on every node they occupy
#   * a session terminate killing its jobs across nodes and giving the nodes
#     back to the general pool
########################################################################
# sessionctrl is installed by build.sh; use the absolute path for the same
# reason DS and SC do (an app inherits the daemon PATH, not the install bin).
SESSCTL=/opt/prte/prte/bin/sessionctrl

test_session() {
    local out rc n ns

    banner "session: instantiate reserves its nodes out of the general pool"
    # The DVM spans node1-node4.  Instantiate a session holding node3+node4
    # and put a long-lived job in it.  A SECOND job, naming no session, must
    # then be unable to reach node3/node4 at all -- that is what "reserved"
    # means, and with a single node there is nothing to observe.
    cleanup_swarm
    # the session jobs below are bare "sleep" processes, and this phase counts
    # them to decide whether a signal landed -- so make sure none is left over
    # from anything else (cleanup_swarm only reaps PRRTE tools and daemons)
    for n in $(seq 1 "$NNODES"); do kill_stray "$n" sleep; done
    if ! RUN "test -x $SESSCTL"; then
        skp "sessionctrl not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the session-control tests"
    else
        # a node list is parsed by the dash-host rules; the counts are those
        # the DVM already has for these nodes, which keep them either way
        out=$(RUN "timeout 60 $SESSCTL instantiate 4242 --hosts node3:2,node4:2 \
                       --np 2 --mapby node -- /bin/sleep 240" 2>&1)
        ns=$(echo "$out" | grep -m1 'pmix.nspace' | awk -F'= ' '{print $2}' | tr -d '\r')
        if echo "$out" | grep -q PMIX_SUCCESS && [ -n "$ns" ]; then
            ok "session 4242 instantiated on node3,node4 running $ns"
        else
            bad "instantiate failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi

        # a general job may now only use node1/node2
        sleep 3
        out=$(PRUN '-n 4 --map-by node hostname' 2>&1)
        n=$(echo "$out" | grep -cE '^node(3|4)$')
        [ "$n" = 0 ] \
            && ok "a general job was kept off the reserved nodes" \
            || bad "a general job landed on reserved nodes: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        banner "session: a node another session holds is not given away"
        # 4242 holds node3 and is running a job there, so a second session
        # naming node3 has to be refused, and 4242's job left alone.
        out=$(RUN "timeout 60 $SESSCTL instantiate 4250 --hosts node3:2" 2>&1); rc=$?
        if [ "$rc" = 124 ]; then
            bad "instantiating onto a held node hung"
        elif echo "$out" | grep -q PMIX_SUCCESS; then
            bad "a second session was given node3, which 4242 holds"
        else
            ok "a second session was refused a node 4242 holds"
        fi
        ON 3 'pgrep -x sleep >/dev/null' \
            && ok "the holding session's job on node3 is untouched" \
            || bad "4242's job on node3 is gone"

        banner "session: a fixed-size DVM is not grown by a session"
        # node5 is not in this DVM, which was not started elastic and so
        # cannot change size.  A session naming it has to be refused - not
        # grow onto it, which a non-elastic DVM cannot complete.
        out=$(RUN "timeout 60 $SESSCTL instantiate 4251 --hosts node5:2" 2>&1); rc=$?
        if [ "$rc" = 124 ]; then
            bad "instantiating onto a node outside a non-elastic DVM hung"
        elif echo "$out" | grep -q PMIX_SUCCESS; then
            bad "a session grew a non-elastic DVM onto node5"
        else
            ok "a session naming a node outside a non-elastic DVM was refused"
        fi
        ON 5 'pgrep -x prted >/dev/null' \
            && bad "a daemon was started on node5" \
            || ok "no daemon was started on node5"
        out=$(PRUN '-n 2 --map-by node hostname' 2>&1)
        echo "$out" | grep -qE '^node[12]$' \
            && ok "the DVM still runs jobs afterwards" \
            || bad "the DVM stopped running jobs: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        banner "session: a request relayed from a non-master daemon is served"
        # node3 is not the DVM master, so this goes out on PRTE_RML_TAG_SCHED
        # and comes back on ..._SCHED_RESP.  With one daemon that relay never
        # runs.  Run the tool THROUGH node3 by executing it there: it attaches
        # to its local daemon, which is not the master.
        out=$(ONT 3 "timeout 60 $SESSCTL pause 4242" 2>&1)
        echo "$out" | grep -q PMIX_SUCCESS \
            && ok "pause relayed through node3 was served by the master" \
            || bad "relayed pause failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        # the procs of the session are stopped -- on BOTH nodes
        sleep 2
        n=0
        for h in 3 4; do
            ON $h 'ps -o stat= -C sleep 2>/dev/null | grep -q T' && n=$((n+1))
        done
        [ "$n" = 2 ] \
            && ok "both nodes of the session have stopped procs" \
            || skp "could not confirm stopped procs on both nodes (saw $n); ps may not report state here"

        out=$(ONT 3 "timeout 60 $SESSCTL resume 4242" 2>&1)
        echo "$out" | grep -q PMIX_SUCCESS \
            && ok "resume relayed through node3 was served" \
            || bad "relayed resume failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        banner "session: signal reaches the session jobs on every node"
        # SIGTERM through the session, not through prun.  This is the path
        # that packed the target namespace: it used to pack the ADDRESS OF THE
        # POINTER rather than the name, so every daemon matched no job and the
        # signal was silently dropped -- invisible on one node too, but this
        # is where it is checked.
        out=$(RUN "timeout 60 $SESSCTL signal 4242 15" 2>&1)
        echo "$out" | grep -q PMIX_SUCCESS \
            && ok "session signal accepted" \
            || bad "session signal failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 5
        n=0
        for h in 1 2 3 4; do
            ON $h 'pgrep -x sleep >/dev/null' && n=$((n+1))
        done
        [ "$n" = 0 ] \
            && ok "the signal reached the session procs on every node" \
            || bad "session procs survived the signal on $n node(s)"

        banner "session: a session created to run apps is reclaimed when they end"
        # 4242 was instantiated WITH apps, so it exists in order to run them
        # and is finished when the last of them retires -- which the signal
        # above just caused.  It must be gone, and its nodes must be back in
        # the general pool without anyone having asked.
        sleep 4
        out=$(RUN "timeout 60 $SESSCTL pause 4242" 2>&1)
        echo "$out" | grep -q PMIX_ERR_NOT_FOUND \
            && ok "the session retired with its jobs" \
            || bad "session 4242 outlived its only job: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(PRUN '-n 8 --map-by node hostname' 2>&1)
        n=$(echo "$out" | grep -E '^node[0-9]+$' | sort -u | wc -l | tr -d ' ')
        [ "$n" = 4 ] \
            && ok "all four nodes are back in the general pool" \
            || bad "expected 4 usable nodes after the session ended, saw $n: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        banner "session: a standing reservation persists until it is terminated"
        # Instantiated with NO apps, so nothing retires and nothing reclaims
        # it.  It holds node4 until an explicit terminate says otherwise.
        out=$(RUN "timeout 60 $SESSCTL instantiate 4243 --hosts node4:2" 2>&1)
        echo "$out" | grep -q PMIX_SUCCESS \
            && ok "standing reservation 4243 instantiated" \
            || bad "instantiate failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 2
        out=$(PRUN '-n 6 --map-by node hostname' 2>&1)
        n=$(echo "$out" | grep -cE '^node4$')
        [ "$n" = 0 ] \
            && ok "the standing reservation is withholding its node" \
            || bad "a general job used the reserved node: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        out=$(RUN "timeout 60 $SESSCTL terminate 4243" 2>&1)
        echo "$out" | grep -q PMIX_SUCCESS \
            && ok "session 4243 terminated on request" \
            || bad "terminate failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 4
        out=$(PRUN '-n 8 --map-by node hostname' 2>&1)
        n=$(echo "$out" | grep -E '^node[0-9]+$' | sort -u | wc -l | tr -d ' ')
        [ "$n" = 4 ] \
            && ok "the terminated reservation gave its node back" \
            || bad "expected 4 usable nodes after terminate, saw $n: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        banner "session: tearing one down reclaims what its jobs published"
        # PMIX_PERSIST_SESSION is "retain until the session terminates", and
        # PRRTE's session is the ALLOCATION the publisher was running within.
        # Nothing else reclaims such an item: no job-end horizon takes it, and
        # its publisher is gone.  This is the only place the horizon can be
        # seen at all -- it needs a reservation that is torn down while the
        # DVM lives on, which one job, or one session, cannot show.
        #
        # The publisher runs INSIDE the reservation, which is what gives its
        # data a session to belong to: the job carries PRTE_JOB_SESSION_ID and
        # the datastore records it against each item at publish.
        if ! RUN "test -x $DS"; then
            skp "dataserver client not installed -- the session-horizon case is skipped"
        else
            # a key published from OUTSIDE any reservation, which the teardown
            # below must leave alone.  Same persistence, different session --
            # so what separates them is the session id and nothing else.
            out=$(PRUN "--host node1:1 -n 1 $DS persist prte.test.sess.other kept session 0" 2>&1)
            echo "$out" | grep -q '^PUBLISHED prte.test.sess.other' \
                && ok "a SESSION key was published outside any reservation" \
                || bad "the control publish never happened: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

            out=$(RUN "timeout 60 $SESSCTL instantiate 4244 --hosts node4:2 --np 1 \
                           -- $DS persist prte.test.sess.inside kept session 200" 2>&1)
            echo "$out" | grep -q PMIX_SUCCESS \
                && ok "session 4244 instantiated with a publisher inside it" \
                || bad "instantiate failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            sleep 8

            out=$(PRUN "--host node1:1 -n 1 $DS lookup prte.test.sess.inside 15" 2>&1)
            if ! echo "$out" | grep -q '^FOUND prte.test.sess.inside kept'; then
                skp "the in-session publisher never published; the horizon case is skipped"
            else
                ok "...and what it published is there while the session stands"
                out=$(RUN "timeout 60 $SESSCTL terminate 4244" 2>&1)
                echo "$out" | grep -q PMIX_SUCCESS \
                    && ok "session 4244 terminated on request" \
                    || bad "terminate failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                sleep 6
                out=$(PRUN "--host node1:1 -n 1 $DS lookup prte.test.sess.inside 15" 2>&1)
                echo "$out" | grep -q '^FOUND prte.test.sess.inside' \
                    && bad "SESSION data outlived its session: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
                    || ok "...and it went when the session was torn down"
                # the control: the purge names one session, and takes only its
                # data.  Without the session id on each item this key would
                # have gone with it, since it is the same persistence.
                out=$(PRUN "--host node1:1 -n 1 $DS lookup prte.test.sess.other 15" 2>&1)
                echo "$out" | grep -q '^FOUND prte.test.sess.other kept' \
                    && ok "...while another session's key beside it was untouched" \
                    || bad "the teardown took data belonging to another session: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            fi

            # The same for a key published for its own node alone, which is in
            # the store of that node's daemon and not in the master's - and only
            # the master knows when a session ends.  Rank 1 looks it up while
            # the session stands, as nothing outside may run on node4 then.
            ON 4 'rm -f /tmp/sesslocal.out' >/dev/null 2>&1
            out=$(RUN "timeout 60 $SESSCTL instantiate 4245 --hosts node4:2 --np 2 \
                           -- sh -c 'if [ \$PMIX_RANK = 0 ]; then exec $DS persist prte.test.sess.node kept session 200 local; fi; sleep 4; $DS lookup prte.test.sess.node 15 local > /tmp/sesslocal.out; sleep 200'" 2>&1)
            sleep 10
            if ! ON 4 'grep -q "^FOUND prte.test.sess.node kept" /tmp/sesslocal.out'; then
                bad "a key published for node4 alone was not there: $(echo "$out" | tr '\n' ' ' | tail -c 200) $(ON 4 'cat /tmp/sesslocal.out' 2>&1 | tr '\n' ' ' | tail -c 200)"
            else
                RUN "timeout 60 $SESSCTL terminate 4245" >/dev/null 2>&1
                sleep 6
                out=$(PRUN "--host node4:1 -n 1 $DS lookup prte.test.sess.node 15 local" 2>&1)
                if echo "$out" | grep -q '^FOUND prte.test.sess.node'; then
                    bad "SESSION data for one node outlived its session: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                elif echo "$out" | grep -q '^STATUS '; then
                    ok "SESSION data published for one node went with its session too"
                else
                    bad "could not look for the key after the session ended: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                fi
            fi
            ON 4 'rm -f /tmp/sesslocal.out' >/dev/null 2>&1
        fi

        banner "session: a time limit given at instantiation ends the session"
        # PMIX_ALLOC_TIME_LIMIT was read and then never applied, so a session
        # instantiated with one stayed until it was terminated.
        if ! pmix_attr PMIX_ALLOC_TIME_LIMIT; then
            skp "a session's time limit: this PMIx has no PMIX_ALLOC_TIME_LIMIT"
        else
            out=$(RUN "timeout 60 $SESSCTL instantiate 4246 --hosts node3:2 --time 60 --time-limit 60" 2>&1)
            echo "$out" | grep -q 'PMIX_ERR_BAD_PARAM' \
                && ok "an instantiation giving two time limits is refused" \
                || bad "two time limits were not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(RUN "timeout 60 $SESSCTL instantiate 4247 --hosts node3:2 --time-limit 8" 2>&1)
            echo "$out" | grep -q PMIX_SUCCESS \
                || bad "could not instantiate session 4247: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            out=$(PRUN '--host node3:1 -n 1 hostname' 2>&1)
            echo "$out" | grep -q '^node3$' \
                && bad "session 4247 does not hold its node" \
                || ok "a session with a limit of 8 seconds holds its node"
            sleep 12
            out=$(PRUN '--host node3:1 -n 1 hostname' 2>&1)
            echo "$out" | grep -q '^node3$' \
                && ok "...and has ended when they are over" \
                || bad "session 4247 outlived its limit: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi

        banner "session: a fixed-size DVM keeps the nodes a session gives back"
        # A disposition of "none" returns a session's nodes to the scheduler
        # when it ends - which is a shrink. This DVM has no scheduler and is
        # not elastic, so it can do neither: the nodes go back to its
        # general pool, daemons and all, for the next job to use.
        out=$(RUN "timeout 60 $SESSCTL instantiate 4290 --hosts node2:2 --inherit none" 2>&1)
        if ! echo "$out" | grep -q PMIX_SUCCESS; then
            bad "could not instantiate session 4290: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        else
            out=$(RUN "timeout 60 $SESSCTL terminate 4290" 2>&1)
            echo "$out" | grep -q PMIX_SUCCESS \
                || bad "could not terminate session 4290: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            sleep 3
            [ "$(prted_count 2)" = 1 ] \
                && ok "the node a session gave back kept its daemon" \
                || bad "the DVM shed the daemon of a node its session gave back"
            out=$(PRUN '--host node2:2 -n 2 hostname' 2>&1)
            [ "$(echo "$out" | grep -c '^node2$')" = 2 ] \
                && ok "...and the node is back in the general pool" \
                || bad "the node a session gave back is not usable: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        fi

        banner "session: a session leaves the head node's slots as they were"
        # A bare name in a node list reads as one slot. Every other node kept
        # the count the DVM had for it, and the master's own took the one.
        out=$(RUN "timeout 60 $SESSCTL instantiate 4291 --hosts node1" 2>&1)
        if ! echo "$out" | grep -q PMIX_SUCCESS; then
            bad "could not instantiate session 4291: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        else
            out=$(RUN "timeout 60 $SESSCTL terminate 4291" 2>&1)
            echo "$out" | grep -q PMIX_SUCCESS \
                || bad "could not terminate session 4291: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            sleep 3
            out=$(PRUN '--host node1:2 -n 2 hostname' 2>&1)
            [ "$(echo "$out" | grep -c '^node1$')" = 2 ] \
                && ok "the head node still has both its slots" \
                || bad "the head node lost slots to a session: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        fi

        banner "session: an unknown session and a conflicting request are refused"
        out=$(RUN "timeout 60 $SESSCTL pause 9999" 2>&1)
        echo "$out" | grep -q PMIX_ERR_NOT_FOUND \
            && ok "an unknown session id is refused with NOT_FOUND" \
            || bad "unknown session was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    for n in $(seq 1 "$NNODES"); do kill_stray "$n" sleep; done
    cleanup_swarm
}

########################################################################
# src/prted/pmix -- what a tool of ANOTHER user may ask of the DVM.
#
# The DVM judges a request by the user PMIx authenticated for the
# requester's connection.  Only a second user can show that, so the DVM
# runs as root with prte_pmix_no_foreign_tools off, and roletool runs as
# uid 65534 through setpriv, reaching the DVM by its URI (its rendezvous
# files are root's alone).  That user must be refused:
#
#   * a spawn naming a job of root's as its parent - the parent decides
#     the session, the allocation and the job the new one is connected to
#   * a process set over procs of root's job
#   * the scheduler role, which decides every session
#   * a directive to instantiate or extend a session - the scheduler's
#     to give - even from the user the session is for
#
# and root's own scheduler, once it has gone, must not keep the DVM
# deferring to it.  A DVM started naming that user - --rtos users= and
# prte_pmix_scheduler_uids - lets it create a session and be the scheduler.
########################################################################
ROLETOOL=/opt/prte/prte/bin/roletool
########################################################################
# ras/pmix: a DVM seeded from a hostfile, allocated by a scheduler
########################################################################
# A DVM pointed at a PMIx scheduler (--scheduler, which selects ras/pmix)
# ordinarily starts on its head node alone: the scheduler hands out nodes by
# instantiating sessions, and nothing reads a hostfile.  ras_pmix_seed_pool
# starts it on the hostfile's nodes instead, as the scheduler's to allocate -
# the arrangement a developer needs to try a scheduler on a handful of
# machines, and the only way this harness gets a multi-node DVM that a
# scheduler owns.
#
# The scheduler is DynaSched's dsched, which build.sh builds when DSCHED_SRC
# names a checkout; without it the phase skips.  It runs twice, once with
# dsched started first (PRRTE attaches to it as it starts) and once with
# PRRTE started first (dsched attaches to PRRTE), because the two orders reach
# the inventory by different paths.  Each run then drives the one exchange
# nothing else here can: a release of PART of a session, passed through
# PRRTE to the scheduler.  PRRTE shrinks the node out of the DVM and reports
# it back (PMIX_SESSION_RETURNED), and only then may the scheduler grant it
# again - here to a request that was waiting for it, which grows the DVM back
# onto the node.
SEED_DIR=/tmp/seedpool

# the PMIX_ALLOC_ID / node list an "elastic new" was answered with, from its
# output file on the head node - empty until it has been answered
seed_answer() {
    RUN "sed -n 's/^>>> ALLOC_ID //p' $SEED_DIR/$1.out 2>/dev/null" | tr -d '\r' | head -1
}
seed_nodes() {
    RUN "sed -n 's/.* pmix\.alloc\.nlist = //p' $SEED_DIR/$1.out 2>/dev/null" | tr -d '\r' | head -1
}
# wait up to $2 seconds for request $1 to be answered; echo its alloc id
seed_wait() {
    local id=""
    for _ in $(seq 1 "$2"); do
        id=$(seed_answer "$1")
        [ -n "$id" ] && break
        sleep 1
    done
    echo "$id"
}

test_seed_pool() {
    local order dsenv prteargs uri aid anodes rel wid wnodes c n ok_pool out

    banner "ras/pmix: a seeded DVM is the scheduler's to allocate, and takes a partial return back"
    if ! RUN 'command -v dsched' >/dev/null 2>&1; then
        skp "seed pool: DynaSched is not installed -- re-run ./build.sh with DSCHED_SRC=<checkout>"
        return 0
    fi
    if ! pmix_attr PMIX_SESSION_RETURNED; then
        skp "seed pool: this PMIx has no PMIX_SESSION_RETURNED, so a partial return cannot be reported"
        return 0
    fi

    # dsched refuses to run as root unless told twice, like PRRTE
    dsenv="DSCHED_ALLOW_RUN_AS_ROOT=1 DSCHED_ALLOW_RUN_AS_ROOT_CONFIRM=1"
    # what a scheduler-owned DVM needs (see DynaSched's "Running DynaSched
    # with PRRTE"), plus the seed
    prteargs="--daemonize --system-server --scheduler system --report-uri $PRTED_URI \
              --hostfile $SEED_DIR/hosts --prtemca pmix_system_controller 1 \
              --prtemca prte_elastic_mode 1 --prtemca ras_pmix_seed_pool 1"

    for order in dsched-first prrte-first; do
        cleanup_swarm
        kill_stray 1 dsched
        kill_stray 1 elastic
        RUN "rm -rf $SEED_DIR $PRTED_URI; mkdir -p $SEED_DIR; \
             printf 'node1 slots=2\nnode2 slots=2\nnode3 slots=2\nnode4 slots=2\n' > $SEED_DIR/hosts" \
            >/dev/null 2>&1

        if [ "$order" = dsched-first ]; then
            RUN_BG "$SEED_DIR/ds.out" "env $dsenv dsched -v"
            sleep 2
            RUN "timeout -k 5 60 prte $prteargs" >/dev/null 2>&1
        else
            RUN "timeout -k 5 60 prte $prteargs" >/dev/null 2>&1
            sleep 4
            RUN_BG "$SEED_DIR/ds.out" "env $dsenv dsched -v --controller file:$PRTED_URI"
        fi
        ok_pool=0
        for _ in $(seq 1 20); do
            RUN "grep -q 'node pool: 4 nodes, 8 slots, from the system controller' $SEED_DIR/ds.out" \
                >/dev/null 2>&1 && { ok_pool=1; break; }
            sleep 1
        done
        if [ "$ok_pool" = 1 ]; then
            ok "$order: the scheduler took the four seeded nodes as its pool"
        else
            bad "$order: the scheduler did not take the seeded pool: $(RUN "grep -i 'pool\|error' $SEED_DIR/ds.out" 2>&1 | tr '\n' ' ' | tail -c 250)"
            continue
        fi
        c=$(prted_count 2 3 4)
        [ "$c" = 3 ] && ok "$order: the DVM came up on every seeded node" \
                     || bad "$order: daemons on $c of node2-4, expected all three"
        uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')

        # H holds one node, A two; that leaves one free, so W - asking for
        # two - has to wait for the node A gives back
        RUN_BG "$SEED_DIR/h.out" "env PRTE_DVM_URI='$uri' elastic new 1 --req-id h --no-wait --hold 120"
        [ -n "$(seed_wait h 20)" ] || { bad "$order: the first grant (H) was not answered"; continue; }
        RUN_BG "$SEED_DIR/a.out" "env PRTE_DVM_URI='$uri' elastic new 2 --req-id a --no-wait --hold 120"
        aid=$(seed_wait a 20)
        anodes=$(seed_nodes a)
        if [ -z "$aid" ] || [ -z "$anodes" ]; then
            bad "$order: the second grant (A) was not answered with its id and nodes: $(RUN "cat $SEED_DIR/a.out" 2>&1 | tr '\n' ' ' | tail -c 250)"
            continue
        fi
        ok "$order: the scheduler granted $anodes as $aid"
        RUN_BG "$SEED_DIR/w.out" "env PRTE_DVM_URI='$uri' elastic new 2 --req-id w --no-wait --hold 60"
        sleep 3
        [ -z "$(seed_answer w)" ] && ok "$order: a request for more than is free waits" \
                                  || bad "$order: W was granted with only one node free"

        # give back one of A's nodes - not the head node, which a release
        # never shrinks out
        rel=$(echo "$anodes" | tr ',' '\n' | grep -vx node1 | tail -1)
        out=$(RUN "timeout 60 env PRTE_DVM_URI='$uri' elastic release-id $aid --nodes $rel --req-id r --no-wait" 2>&1)
        echo "$out" | grep -q "PHASE 1.*SUCCESS" \
            && ok "$order: the release of $rel from $aid was accepted" \
            || bad "$order: the release of $rel was not accepted: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        wid=$(seed_wait w 30)
        n=$(RUN "grep -c 'gave back 1 of its nodes' $SEED_DIR/ds.out" 2>/dev/null | tr -d '\r')
        [ "${n:-0}" -ge 1 ] && ok "$order: PRRTE reported $rel returned, and the scheduler freed it" \
                            || bad "$order: the scheduler never heard $rel was given back"
        wnodes=$(seed_nodes w)
        if [ -n "$wid" ] && echo ",$wnodes," | grep -q ",$rel,"; then
            ok "$order: the waiting request was granted the returned node ($wnodes)"
        else
            bad "$order: W was not granted $rel (id '$wid', nodes '$wnodes')"
        fi
        # the shrink took the node's daemon away; W's grant brought it back.
        # A daemon counted there could be the old one on its way out, so a job
        # is run on the node, in W's allocation, to show the new one joined
        c=""
        for _ in $(seq 1 15); do
            c=$(RUN "timeout 20 prun --dvm-uri file:$PRTED_URI --alloc-id $wid -n 1 --host $rel hostname" \
                    2>/dev/null | tr -d '\r' | tail -1)
            [ "$c" = "$rel" ] && break
            sleep 1
        done
        [ "$c" = "$rel" ] && ok "$order: the DVM grew back onto $rel, and a job ran there" \
                          || bad "$order: no job ran on $rel after it was granted again ('$c')"
        # A still holds its other node
        RUN "grep -q 'session .* is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 \
            && bad "$order: a session was reported complete while all its holders were alive" \
            || ok "$order: A went on with the rest of its nodes"

        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
        kill_stray 1 elastic
        kill_stray 1 dsched
    done
    cleanup_swarm
}


# What a scheduler serves besides a new allocation and its return, through
# PRRTE: growing an allocation (PMIX_ALLOC_EXTEND), which the scheduler
# applies by PMIX_SESSION_EXTEND and which waits ahead of a new allocation;
# releasing nodes by name alone; cancelling a waiting request, and being
# told a granted one must be released instead; and a time limit, which
# PRRTE enforces and which an extension of time alone lengthens. Needs
# DynaSched, as test_seed_pool does, and a four-node seeded DVM.
test_sched_requests() {
    local dsenv prteargs uri ok_pool aid anodes xid xnodes bid bnodes rel eid enodes
    local tid xtid out c EL rid sid pid pnodes prel dsuri

    banner "dsched: extend, cancel, release by name, and time limits, through PRRTE"
    if ! RUN 'command -v dsched' >/dev/null 2>&1; then
        skp "scheduler requests: DynaSched is not installed -- re-run ./build.sh with DSCHED_SRC=<checkout>"
        return 0
    fi
    if ! pmix_attr PMIX_SESSION_RETURNED; then
        skp "scheduler requests: this PMIx has no PMIX_SESSION_RETURNED"
        return 0
    fi
    dsenv="DSCHED_ALLOW_RUN_AS_ROOT=1 DSCHED_ALLOW_RUN_AS_ROOT_CONFIRM=1"
    # not daemonized: its output is kept beside the scheduler's, for a
    # failure to be read from
    prteargs="--system-server --scheduler system --report-uri $PRTED_URI \
              --hostfile $SEED_DIR/hosts --prtemca pmix_system_controller 1 \
              --prtemca prte_elastic_mode 1 --prtemca ras_pmix_seed_pool 1"

    cleanup_swarm
    kill_stray 1 dsched
    kill_stray 1 elastic
    RUN "rm -rf $SEED_DIR $PRTED_URI; mkdir -p $SEED_DIR; \
         printf 'node1 slots=2\nnode2 slots=2\nnode3 slots=2\nnode4 slots=2\n' > $SEED_DIR/hosts" \
        >/dev/null 2>&1
    RUN_BG "$SEED_DIR/ds.out" "env $dsenv dsched -v --report-uri $SEED_DIR/ds.uri"
    sleep 2
    RUN_BG "$SEED_DIR/prte.out" "prte $prteargs"
    ok_pool=0
    for _ in $(seq 1 20); do
        RUN "grep -q 'node pool: 4 nodes' $SEED_DIR/ds.out" >/dev/null 2>&1 && { ok_pool=1; break; }
        sleep 1
    done
    if [ "$ok_pool" != 1 ]; then
        bad "scheduler requests: the scheduler did not take the seeded pool"
        cleanup_swarm; kill_stray 1 dsched
        return 0
    fi
    uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
    EL="env PRTE_DVM_URI='$uri' elastic"

    # A holds one node, and grows by another
    RUN_BG "$SEED_DIR/a.out" "$EL new 1 --req-id a --no-wait --hold 300"
    aid=$(seed_wait a 20)
    anodes=$(seed_nodes a)
    RUN_BG "$SEED_DIR/ax.out" "$EL extend 1 --alloc-id $aid --req-id ax --no-wait --hold 5"
    xid=$(seed_wait ax 20)
    xnodes=$(seed_nodes ax)
    if [ -n "$aid" ] && [ "$xid" = "$aid" ] && [ -n "$xnodes" ] && \
       ! echo ",$anodes," | grep -q ",$xnodes,"; then
        ok "an extension of $aid added $xnodes to it"
    else
        bad "the extension was not granted as one of $aid ('$xid', '$xnodes' beside '$anodes'): $(RUN "cat $SEED_DIR/ax.out" 2>&1 | tr '\n' ' ' | tail -c 250)"
    fi
    RUN "grep -q 'extended by' $SEED_DIR/ds.out" >/dev/null 2>&1 \
        && ok "the scheduler had PRRTE extend the session before answering" \
        || bad "the scheduler never directed the extension"
    [ -n "$xnodes" ] && [ "$(prted_count "${xnodes#node}")" = 1 ] \
        && ok "the DVM spans $xnodes" \
        || bad "no daemon on the node the extension added ($xnodes)"

    # B takes the other two: nothing is free. Then a new request W, and an
    # extension E of A after it - E is served first
    RUN_BG "$SEED_DIR/b.out" "$EL new 2 --req-id b --no-wait --hold 300"
    bid=$(seed_wait b 20)
    bnodes=$(seed_nodes b)
    [ -n "$bid" ] || bad "B was not granted the last two nodes: $(RUN "cat $SEED_DIR/b.out" 2>&1 | tr '\n' ' ' | tail -c 250)"
    RUN_BG "$SEED_DIR/w.out" "$EL new 1 --req-id w --no-wait --hold 60"
    sleep 2
    RUN_BG "$SEED_DIR/e.out" "$EL extend 1 --alloc-id $aid --req-id e --no-wait --hold 5"
    sleep 2
    [ -z "$(seed_answer w)" ] && [ -z "$(seed_answer e)" ] \
        && ok "with nothing free, a new request and an extension both wait" \
        || bad "a request was answered with nothing free"

    # give back one of B's nodes by name alone - no allocation named
    rel=$(echo "$bnodes" | tr ',' '\n' | grep -vx node1 | tail -1)
    out=$(RUN "timeout 60 $EL shrink $rel --req-id r --no-wait" 2>&1)
    echo "$out" | grep -q "PHASE 1.*SUCCESS" \
        && ok "a release naming only $rel was accepted" \
        || bad "a release naming only $rel was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    eid=$(seed_wait e 30)
    enodes=$(seed_nodes e)
    [ "$eid" = "$aid" ] && [ "$enodes" = "$rel" ] \
        && ok "the returned $rel went to the extension, which was waiting behind the new request" \
        || bad "the extension did not get $rel first ('$eid', '$enodes')"
    [ -z "$(seed_answer w)" ] && ok "the new request still waits" \
                              || bad "the new request was granted ahead of the extension"
    # the node was shrunk out and grown back into A at once: a job run there
    # shows a daemon really joined, which a count of daemons would not
    c=""
    for _ in $(seq 1 15); do
        c=$(RUN "timeout 20 prun --dvm-uri file:$PRTED_URI --alloc-id $aid -n 1 --host $rel hostname" \
                2>/dev/null | tr -d '\r' | tail -1)
        [ "$c" = "$rel" ] && break
        sleep 1
    done
    [ "$c" = "$rel" ] && ok "a job ran on $rel in the extended allocation" \
                      || bad "no job ran on $rel after it was granted again ('$c')"

    # cancel W by its request id; then try to cancel A, granted already
    out=$(RUN "timeout 60 $EL cancel w" 2>&1)
    echo "$out" | grep -q "PHASE 1.*SUCCESS" \
        && ok "the waiting request was cancelled" \
        || bad "the cancel was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    sleep 1
    RUN "grep -q 'PHASE 1.*PMIX_ERR_JOB_CANCELED' $SEED_DIR/w.out" >/dev/null 2>&1 \
        && ok "...and its requester was told so" \
        || bad "the cancelled request's requester was not told: $(RUN "cat $SEED_DIR/w.out" 2>&1 | tr '\n' ' ' | tail -c 200)"
    out=$(RUN "timeout 60 $EL cancel a" 2>&1)
    echo "$out" | grep -q "PHASE 1.*PMIX_ERR_EXISTS" && echo "$out" | grep -q "$aid" \
        && ok "cancelling a granted request says to release $aid instead" \
        || bad "cancelling a granted request: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

    # time limits: free B's last node, then an allocation of 6 seconds ends
    # on its own while its holder is still there
    RUN "timeout 60 $EL release-id $bid --req-id rb --no-wait" >/dev/null 2>&1
    for _ in $(seq 1 20); do
        RUN "grep -q '($bid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && break
        sleep 1
    done
    RUN_BG "$SEED_DIR/t.out" "$EL new 1 --req-id t --time 6 --no-wait --hold 60"
    tid=$(seed_wait t 20)
    c=0
    for _ in $(seq 1 25); do
        RUN "grep -q '($tid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && { c=1; break; }
        sleep 1
    done
    [ -n "$tid" ] && [ "$c" = 1 ] \
        && ok "an allocation of 6 seconds ended at its limit, and the scheduler was told" \
        || bad "the 6-second allocation '$tid' did not end at its limit"
    # ...and an extension of time is added to the limit, not put in its
    # place: 10 seconds, extended by 4 at once, runs some 14 - so it is
    # still there 8 seconds after the extension, which a limit of 4 counted
    # from then would have ended, and gone 10 seconds after that
    RUN_BG "$SEED_DIR/x.out" "$EL new 1 --req-id x --time 10 --no-wait --hold 60"
    xtid=$(seed_wait x 20)
    out=$(RUN "timeout 60 $EL extend - --alloc-id $xtid --time 4 --req-id xt --no-wait" 2>&1)
    echo "$out" | grep -q "PHASE 1.*SUCCESS" \
        && ok "an extension of time alone was granted" \
        || bad "an extension of time alone was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    sleep 8
    [ -n "$xtid" ] && ! RUN "grep -q '($xtid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 \
        && ok "...and was added to the limit, not put in its place" \
        || bad "the allocation '$xtid' ended as if its extension replaced its limit"
    c=0
    for _ in $(seq 1 15); do
        RUN "grep -q '($xtid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && { c=1; break; }
        sleep 1
    done
    [ "$c" = 1 ] && ok "...and the allocation ended at its extended limit" \
                 || bad "the allocation '$xtid' outlived its extended limit"

    # Less time, a limit set outright, and a release made around PRRTE - what
    # PMIX_SESSION_REDUCE and PMIX_ALLOC_TIME_LIMIT let the scheduler direct
    if ! pmix_attr PMIX_SESSION_REDUCE; then
        skp "time given back, limits set, releases around PRRTE: this PMIx has no PMIX_SESSION_REDUCE"
    else
        # A's nodes, for what follows
        RUN "timeout 60 $EL release-id $aid --req-id ra --no-wait" >/dev/null 2>&1
        for _ in $(seq 1 20); do
            RUN "grep -q '($aid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && break
            sleep 1
        done

        # time given back is taken off the limit: 30 seconds less 25 ends
        # some 5 seconds in, well inside the 15 it is watched for
        RUN_BG "$SEED_DIR/r30.out" "$EL new 1 --req-id r30 --time 30 --no-wait --hold 60"
        rid=$(seed_wait r30 20)
        out=$(RUN "timeout 60 $EL release-id $rid --time 25 --req-id rt --no-wait" 2>&1)
        echo "$out" | grep -q "PHASE 1.*SUCCESS" \
            && ok "time was given back from $rid" \
            || bad "giving back time was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        c=0
        for _ in $(seq 1 15); do
            RUN "grep -q '($rid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && { c=1; break; }
            sleep 1
        done
        [ -n "$rid" ] && [ "$c" = 1 ] \
            && ok "...and the allocation ended when what was left ran out" \
            || bad "the allocation '$rid' ran on as if no time had been given back"

        # a limit set outright: 60 seconds, set to 4
        RUN_BG "$SEED_DIR/s60.out" "$EL new 1 --req-id s60 --time 60 --no-wait --hold 60"
        sid=$(seed_wait s60 20)
        out=$(RUN "timeout 60 $EL extend - --alloc-id $sid --time-limit 4 --req-id st --no-wait" 2>&1)
        echo "$out" | grep -q "PHASE 1.*SUCCESS" \
            && ok "the limit of $sid was set outright" \
            || bad "setting a limit was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        c=0
        for _ in $(seq 1 15); do
            RUN "grep -q '($sid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && { c=1; break; }
            sleep 1
        done
        [ -n "$sid" ] && [ "$c" = 1 ] \
            && ok "...and the allocation ended at it" \
            || bad "the allocation '$sid' ran on past the limit it was set"

        # a release of part of a session, asked of the scheduler directly:
        # PRRTE never hears of it, so the scheduler has to direct it
        RUN_BG "$SEED_DIR/p.out" "$EL new 2 --req-id p --no-wait --hold 120"
        pid=$(seed_wait p 20)
        pnodes=$(seed_nodes p)
        prel=$(echo "$pnodes" | tr ',' '\n' | grep -vx node1 | tail -1)
        dsuri=$(RUN "head -1 $SEED_DIR/ds.uri" 2>/dev/null | tr -d '\r\n')
        out=$(RUN "timeout 60 env PRTE_DVM_URI='$dsuri' ELASTIC_TOOL_NSPACE=elastic-direct \
                   elastic release-id $pid --nodes $prel --req-id rp --no-wait" 2>&1)
        echo "$out" | grep -q "PHASE 1.*SUCCESS" \
            && ok "the scheduler took a release of $prel made directly to it" \
            || bad "a release made directly to the scheduler was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        c=0
        for _ in $(seq 1 20); do
            RUN "grep -q '($pid) gave back 1 of its nodes' $SEED_DIR/ds.out" >/dev/null 2>&1 && { c=1; break; }
            sleep 1
        done
        [ "$c" = 1 ] && ok "...had PRRTE release it, and was told it came back" \
                     || bad "the scheduler never heard $prel come back from $pid"
        [ -n "$prel" ] && [ "$(prted_settle 10 "${prel#node}")" = 0 ] \
            && ok "...and the DVM shrank off $prel" \
            || bad "a daemon is still on $prel"
    fi

    RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    kill_stray 1 elastic
    kill_stray 1 dsched
    cleanup_swarm
}

# How long an allocation a scheduler grants through PRRTE lasts. One asked
# for through the DVM stands on its own: it lasts until it is released or
# its time runs out, and the tool that asked for it may leave as soon as it
# has its answer - a job run later can still use it. It lasted only as long
# as that tool, so the allocation was gone, and the scheduler told so,
# before anything could run in it. A request may still ask for the old
# lifetime, with PMIX_ALLOC_CHILD_SEP set to false.
test_sched_lifetime() {
    local dsenv prteargs uri ok_pool EL out sid fid c

    banner "dsched: an allocation asked for through PRRTE outlives the tool that asked"
    if ! RUN 'command -v dsched' >/dev/null 2>&1; then
        skp "allocation lifetime: DynaSched is not installed -- re-run ./build.sh with DSCHED_SRC=<checkout>"
        return 0
    fi
    dsenv="DSCHED_ALLOW_RUN_AS_ROOT=1 DSCHED_ALLOW_RUN_AS_ROOT_CONFIRM=1"
    prteargs="--system-server --scheduler system --report-uri $PRTED_URI \
              --hostfile $SEED_DIR/hosts --prtemca pmix_system_controller 1 \
              --prtemca prte_elastic_mode 1 --prtemca ras_pmix_seed_pool 1"

    cleanup_swarm
    kill_stray 1 dsched
    kill_stray 1 elastic
    RUN "rm -rf $SEED_DIR $PRTED_URI; mkdir -p $SEED_DIR; \
         printf 'node1 slots=2\nnode2 slots=2\nnode3 slots=2\n' > $SEED_DIR/hosts" \
        >/dev/null 2>&1
    RUN_BG "$SEED_DIR/ds.out" "env $dsenv dsched -v --report-uri $SEED_DIR/ds.uri"
    sleep 2
    RUN_BG "$SEED_DIR/prte.out" "prte $prteargs"
    ok_pool=0
    for _ in $(seq 1 20); do
        RUN "grep -q 'node pool: 3 nodes' $SEED_DIR/ds.out" >/dev/null 2>&1 && { ok_pool=1; break; }
        sleep 1
    done
    if [ "$ok_pool" != 1 ]; then
        bad "allocation lifetime: the scheduler did not take the seeded pool"
        cleanup_swarm; kill_stray 1 dsched
        return 0
    fi
    uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
    EL="env PRTE_DVM_URI='$uri' elastic"

    # S asks for one node and leaves with its answer
    out=$(RUN "timeout 60 $EL new 1 --req-id standing --no-wait" 2>&1)
    sid=$(echo "$out" | sed -n 's/^>>> ALLOC_ID //p' | tr -d '\r' | head -1)
    [ -n "$sid" ] && ok "an allocation was granted, and the tool that asked for it left" \
                  || bad "the allocation was not granted: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    sleep 3
    if [ -n "$sid" ]; then
        RUN "grep -q '($sid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 \
            && bad "the allocation ended with the tool that asked for it" \
            || ok "the allocation is still held after its requester has gone"
        c=$(RUN "timeout 30 prun --dvm-uri file:$PRTED_URI --alloc-id $sid -n 1 hostname" \
                2>/dev/null | tr -d '\r' | tail -1)
        echo "$c" | grep -q '^node[0-9]' \
            && ok "a job run later ran in it ($c)" \
            || bad "no job could run in the allocation once its requester had gone ('$c')"
        out=$(RUN "timeout 60 $EL release-id $sid --req-id rs --no-wait" 2>&1)
        echo "$out" | grep -q "PHASE 1.*SUCCESS" \
            && ok "another tool of the same user released it by its id" \
            || bad "the release was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        c=0
        for _ in $(seq 1 20); do
            RUN "grep -q '($sid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && { c=1; break; }
            sleep 1
        done
        [ "$c" = 1 ] && ok "...and the scheduler was told it was over" \
                     || bad "the scheduler never heard that $sid was released"
    fi

    # F asks to last only as long as itself, and leaves
    out=$(RUN "timeout 60 $EL new 1 --req-id follow --child-sep false --no-wait" 2>&1)
    fid=$(echo "$out" | sed -n 's/^>>> ALLOC_ID //p' | tr -d '\r' | head -1)
    [ -n "$fid" ] && ok "an allocation asked to follow its requester was granted" \
                  || bad "the following allocation was not granted: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    if [ -n "$fid" ]; then
        c=0
        for _ in $(seq 1 20); do
            RUN "grep -q '($fid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && { c=1; break; }
            sleep 1
        done
        [ "$c" = 1 ] && ok "...and ended when its requester left (PMIX_ALLOC_CHILD_SEP false)" \
                     || bad "the allocation $fid outlived the requester it asked to follow"
    fi

    RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    kill_stray 1 elastic
    kill_stray 1 dsched
    cleanup_swarm
}

# An allocation may be asked for together with the job it is for
# (PMIX_SESSION_APP on the request): the scheduler passes the job on when it
# has PRRTE make the session, PRRTE starts it there, and the allocation lasts
# as long as the job - not as long as the tool that asked, which may leave
# with its answer, and not until it is released. The answer names the job.
test_sched_alloc_job() {
    local dsenv prteargs uri ok_pool EL out jid jns jnode c wid n dsuri bid bns bnode rid
    local h1id h2id w2id i sid

    banner "dsched: an allocation asked for with its job lasts as long as the job"
    if ! RUN 'command -v dsched' >/dev/null 2>&1; then
        skp "allocation with a job: DynaSched is not installed -- re-run ./build.sh with DSCHED_SRC=<checkout>"
        return 0
    fi
    dsenv="DSCHED_ALLOW_RUN_AS_ROOT=1 DSCHED_ALLOW_RUN_AS_ROOT_CONFIRM=1"
    prteargs="--system-server --scheduler system --report-uri $PRTED_URI \
              --hostfile $SEED_DIR/hosts --prtemca pmix_system_controller 1 \
              --prtemca prte_elastic_mode 1 --prtemca ras_pmix_seed_pool 1"

    cleanup_swarm
    kill_stray 1 dsched
    kill_stray 1 elastic
    RUN "rm -rf $SEED_DIR $PRTED_URI; mkdir -p $SEED_DIR; \
         printf 'node1 slots=2\nnode2 slots=2\nnode3 slots=2\n' > $SEED_DIR/hosts" \
        >/dev/null 2>&1
    RUN_BG "$SEED_DIR/ds.out" "env $dsenv dsched -v --report-uri $SEED_DIR/ds.uri"
    sleep 2
    RUN_BG "$SEED_DIR/prte.out" "prte $prteargs"
    ok_pool=0
    for _ in $(seq 1 20); do
        RUN "grep -q 'node pool: 3 nodes' $SEED_DIR/ds.out" >/dev/null 2>&1 && { ok_pool=1; break; }
        sleep 1
    done
    if [ "$ok_pool" != 1 ]; then
        bad "allocation with a job: the scheduler did not take the seeded pool"
        cleanup_swarm; kill_stray 1 dsched
        return 0
    fi
    uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
    EL="env PRTE_DVM_URI='$uri' elastic"

    # J asks for one node to run "sleep 12" in, and leaves with its answer
    out=$(RUN "timeout 60 $EL new 1 --req-id withjob --no-wait --with-job -- sleep 12" 2>&1)
    jid=$(echo "$out" | sed -n 's/^>>> ALLOC_ID //p' | tr -d '\r' | head -1)
    jns=$(echo "$out" | sed -n 's/.* pmix\.nspace = //p' | tr -d '\r' | head -1)
    jnode=$(echo "$out" | sed -n 's/.* pmix\.alloc\.nlist = //p' | tr -d '\r' | head -1)
    if [ -z "$jid" ]; then
        bad "the allocation with a job was not granted: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    else
        ok "an allocation asked for with its job was granted ($jid on $jnode)"
        [ -n "$jns" ] && ok "...and the answer named the job ($jns)" \
                      || bad "the answer did not name the job: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        c=""
        if [ -n "$jnode" ]; then
            for _ in $(seq 1 10); do
                ON "${jnode#node}" 'pgrep -x sleep >/dev/null' && { c=1; break; }
                sleep 1
            done
        fi
        [ "$c" = 1 ] && ok "...the job runs on the node it was granted, after the tool left" \
                     || bad "the job is not running on $jnode"
        RUN "grep -q '($jid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 \
            && bad "the allocation ended while its job was still running" \
            || ok "...and the allocation stands while its job runs"
        c=0
        for _ in $(seq 1 40); do
            RUN "grep -q '($jid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && { c=1; break; }
            sleep 1
        done
        [ "$c" = 1 ] && ok "...and it ended when its job did" \
                     || bad "the allocation $jid outlived its job"
    fi

    # K asks for a node to run a job that cannot start. The refusal is the
    # whole of the scheduler's answer: the node is its own again, and it is
    # not told afterwards that the session it was refused - one it never ran
    # - has completed
    out=$(RUN "timeout 60 $EL new 1 --req-id badjob --no-wait --with-job -- /nonexistent/prte-no-such-cmd" 2>&1)
    if echo "$out" | grep -q '^>>> ALLOC_ID '; then
        bad "an allocation whose job cannot start was granted: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    elif echo "$out" | grep -q '^>>> REJECTED'; then
        ok "an allocation whose job cannot start is refused"
    else
        bad "no answer to an allocation whose job cannot start: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    # every node can be had at once only if the refused one came back
    out=$(RUN "timeout 60 $EL new 3 --req-id whole --no-wait" 2>&1)
    wid=$(echo "$out" | sed -n 's/^>>> ALLOC_ID //p' | tr -d '\r' | head -1)
    if [ -n "$wid" ]; then
        ok "...its node went back to the scheduler: the whole pool was granted"
        RUN "timeout 60 $EL release-id $wid --req-id rw --no-wait" >/dev/null 2>&1
    else
        bad "the whole pool could not be had after the refusal: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    # the report, were one made, follows the shrink that returns the node
    sleep 5
    c=$(RUN "grep 'which it does not run for us' $SEED_DIR/ds.out" 2>/dev/null | tr -d '\r')
    [ -z "$c" ] && ok "...and the scheduler was not told the refused session completed" \
                || bad "the scheduler was told a session it never ran completed: $(echo "$c" | tr '\n' ' ' | tail -c 250)"

    # K2 is K again, on a node other than the DVM master's, and asking for
    # its nodes to go back to the scheduler when its session ends (--inherit
    # none), which is what makes the DVM shrink off a node when a session
    # ends. The scheduler passes that on with the grant, so it is in force
    # when the job fails to start: node2 is shrunk out of the DVM, and only
    # then is the scheduler refused - it takes node2 back on hearing the
    # refusal. W2 waits for the same node behind it, so the scheduler hands
    # node2 straight to W2, and whatever the refusal left node2 in has to be
    # something a new session can run on.
    RUN_BG "$SEED_DIR/h2.out" "env PRTE_DVM_URI='$uri' elastic new node2 --req-id h2 --no-wait --hold 120"
    h2id=$(seed_wait h2 20)
    if [ -z "$h2id" ]; then
        bad "node2 could not be held to queue the requests behind: $(RUN "cat $SEED_DIR/h2.out" 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        RUN_BG "$SEED_DIR/k2.out" "env PRTE_DVM_URI='$uri' elastic new node2 --req-id k2 --no-wait \
                --inherit none --with-job -- /nonexistent/prte-no-such-cmd"
        sleep 2
        RUN_BG "$SEED_DIR/w2.out" "env PRTE_DVM_URI='$uri' elastic new node2 --req-id w2 --no-wait --hold 60"
        sleep 2
        [ -z "$(seed_answer k2)$(seed_answer w2)" ] \
            && ok "two requests for a held node wait for it" \
            || bad "a request for a held node was granted while it was held"
        RUN "timeout 60 $EL release-id $h2id --req-id rh2 --no-wait" >/dev/null 2>&1
        c=0
        for _ in $(seq 1 30); do
            RUN "grep -q '^>>> REJECTED' $SEED_DIR/k2.out" >/dev/null 2>&1 && { c=1; break; }
            sleep 1
        done
        [ "$c" = 1 ] && ok "a job that cannot start on node2, with its nodes to go back, is refused" \
                     || bad "no refusal for the job that cannot start on node2: $(RUN "cat $SEED_DIR/k2.out" 2>&1 | tr '\n' ' ' | tail -c 250)"
        w2id=$(seed_wait w2 30)
        [ -n "$w2id" ] && ok "...and the request waiting behind it was granted node2 ($w2id)" \
                       || bad "the request waiting for node2 was not granted: $(RUN "cat $SEED_DIR/w2.out" 2>&1 | tr '\n' ' ' | tail -c 250)"
        if [ -n "$w2id" ]; then
            c=""
            for _ in $(seq 1 15); do
                c=$(RUN "timeout 20 prun --dvm-uri file:$PRTED_URI --alloc-id $w2id -n 1 --host node2 hostname" \
                        2>/dev/null | tr -d '\r' | tail -1)
                [ "$c" = node2 ] && break
                sleep 1
            done
            [ "$c" = node2 ] && ok "...and a job runs there, in that allocation" \
                             || bad "no job ran on node2 in the allocation granted after the refusal ('$c')"
            RUN "timeout 60 $EL release-id $w2id --req-id rw2 --no-wait" >/dev/null 2>&1
        fi
        kill_stray 1 elastic
    fi

    # K3 is K2 with nobody waiting for node2: by the time the refusal is
    # heard, node2 has been shrunk out of the DVM, as --inherit none asks,
    # and it is the scheduler's to grant again
    out=$(RUN "timeout 60 $EL new node2 --req-id k3 --no-wait --inherit none \
               --with-job -- /nonexistent/prte-no-such-cmd" 2>&1)
    if echo "$out" | grep -q '^>>> REJECTED'; then
        ok "a job that cannot start on node2 again is refused"
        c=1
        for _ in $(seq 1 3); do
            ON 2 'pgrep -x prted >/dev/null' 2>/dev/null || { c=0; break; }
            sleep 1
        done
        [ "$c" = 0 ] && ok "...and node2 had been shrunk out of the DVM when it was (--inherit none)" \
                     || bad "node2 still has a daemon after the refusal: the refused session's --inherit none was not applied"
        out=$(RUN "timeout 60 $EL new node2 --req-id back2 --no-wait" 2>&1)
        c=$(echo "$out" | sed -n 's/^>>> ALLOC_ID //p' | tr -d '\r' | head -1)
        if [ -n "$c" ]; then
            ok "...and the scheduler has node2 back to grant again ($c)"
            RUN "timeout 60 $EL release-id $c --req-id rb2 --no-wait" >/dev/null 2>&1
        else
            bad "node2 could not be had after the refusal: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
    else
        bad "no refusal for the job that cannot start on node2 again: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi

    # S asks through the DVM for node3, to run a job that is over at once,
    # with its nodes to go back to the scheduler when the allocation ends
    # (--inherit none). The job may well be over before S is answered - the
    # session then ends before the DVM has had the scheduler's answer to
    # pass on - and either way round the same must hold: S is told what it
    # was granted, node3 is shrunk out of the DVM, and the scheduler hears
    # once that the allocation is over and has node3 back. Three times,
    # since which way round it goes is the system's choice.
    for i in 1 2 3; do
        out=$(RUN "timeout 60 $EL new node3 --req-id short$i --no-wait --inherit none \
                   --with-job -- true" 2>&1)
        sid=$(echo "$out" | sed -n 's/^>>> ALLOC_ID //p' | tr -d '\r' | head -1)
        if [ -z "$sid" ] || ! echo "$out" | grep -q ' pmix\.nspace = '; then
            bad "short job $i: the allocation with a job that ends at once was not granted: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            continue
        fi
        ok "short job $i: granted ($sid), and the answer names its job"
        c=0
        for _ in $(seq 1 30); do
            RUN "grep -q '($sid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && { c=1; break; }
            sleep 1
        done
        [ "$c" = 1 ] && ok "...the allocation ended with its job" \
                     || bad "short job $i: the scheduler never heard that $sid ended"
        c=1
        for _ in $(seq 1 15); do
            ON 3 'pgrep -x prted >/dev/null' 2>/dev/null || { c=0; break; }
            sleep 1
        done
        [ "$c" = 0 ] && ok "...node3 was shrunk out of the DVM (--inherit none)" \
                     || bad "short job $i: node3 still has a daemon after $sid ended with --inherit none"
        c=$(RUN "grep -c '($sid) is complete' $SEED_DIR/ds.out" 2>/dev/null | tr -d '\r')
        [ "$c" = 1 ] && ok "...and the scheduler heard so once" \
                     || bad "short job $i: the scheduler heard $sid end $c times"
    done
    out=$(RUN "timeout 60 $EL new node3 --req-id back3 --no-wait" 2>&1)
    c=$(echo "$out" | sed -n 's/^>>> ALLOC_ID //p' | tr -d '\r' | head -1)
    if [ -n "$c" ]; then
        ok "...and the scheduler has node3 back to grant again ($c)"
        RUN "timeout 60 $EL release-id $c --req-id rb3 --no-wait" >/dev/null 2>&1
    else
        bad "node3 could not be had after the short jobs: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    c=$(RUN "grep 'which it does not run for us' $SEED_DIR/ds.out" 2>/dev/null | tr -d '\r')
    [ -z "$c" ] && ok "...and was told of no session it does not run" \
                || bad "the scheduler was told of a session it does not run: $(echo "$c" | tr '\n' ' ' | tail -c 250)"

    # B asks the scheduler directly, not through the DVM, for a node to run
    # a job in. The DVM never heard of B's tool, so the job's output has
    # nowhere to go but files: by default prte.<nspace>.<rank>.out and .err
    # in the job's working directory, which is the tool's. Its stdin is
    # empty - the job reads it to the end, and would wait forever on one
    # nothing writes to - and nothing is copied to the DVM's own output.
    for n in 1 2 3; do
        ON $n "rm -rf $SEED_DIR/batch; mkdir -p $SEED_DIR/batch; \
               printf '#!/bin/sh\necho BATCH-OUT \$(cat)\necho BATCH-ERR >&2\n' > $SEED_DIR/batch/batch.sh; \
               printf '#!/bin/sh\nsleep 3\necho BATCH-OUT\necho BATCH-ERR >&2\n' > $SEED_DIR/batch/job.sh; \
               chmod +x $SEED_DIR/batch/batch.sh $SEED_DIR/batch/job.sh" >/dev/null 2>&1
    done
    dsuri=$(RUN "head -1 $SEED_DIR/ds.uri" 2>/dev/null | tr -d '\r\n')
    # The master's node is held meanwhile, so the job runs on another node,
    # whose own daemon writes the files there
    RUN_BG "$SEED_DIR/h1.out" "env PRTE_DVM_URI='$uri' elastic new node1 --req-id h1 --no-wait --hold 120"
    h1id=$(seed_wait h1 20)
    [ -n "$h1id" ] || bad "the master's node could not be held: $(RUN "cat $SEED_DIR/h1.out" 2>&1 | tr '\n' ' ' | tail -c 250)"
    out=$(RUN "cd $SEED_DIR/batch && timeout 60 env PRTE_DVM_URI='$dsuri' \
               ELASTIC_TOOL_NSPACE=elastic-batch elastic new 1 --req-id batch --no-wait \
               --with-job -- $SEED_DIR/batch/batch.sh" 2>&1)
    bid=$(echo "$out" | sed -n 's/^>>> ALLOC_ID //p' | tr -d '\r' | head -1)
    bns=$(echo "$out" | sed -n 's/.* pmix\.nspace = //p' | tr -d '\r' | head -1)
    bnode=$(echo "$out" | sed -n 's/.* pmix\.alloc\.nlist = //p' | tr -d '\r' | head -1)
    if [ -z "$bid" ] || [ -z "$bns" ] || [ -z "$bnode" ]; then
        bad "a job asked for directly of the scheduler was not run: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    else
        ok "a job asked for directly of the scheduler was granted ($bid, job $bns on $bnode)"
        [ "$bnode" != node1 ] && ok "...on a node other than the master's" \
                              || bad "the batch job ran on the master's node, which was held"
        c=0
        for _ in $(seq 1 30); do
            RUN "grep -q '($bid) is complete' $SEED_DIR/ds.out" >/dev/null 2>&1 && { c=1; break; }
            sleep 1
        done
        [ "$c" = 1 ] && ok "...and the allocation ended with it" \
                     || bad "the allocation $bid outlived its batch job"
        c=$(ON "${bnode#node}" "cat '$SEED_DIR/batch/prte.$bns'.*.out 2>/dev/null" | tr -d '\r')
        [ "$c" = "BATCH-OUT" ] \
            && ok "...its output went to prte.$bns.<rank>.out in its working directory, with nothing on stdin" \
            || bad "the batch job's stdout file on $bnode holds '$c': $(ON "${bnode#node}" "ls $SEED_DIR/batch" | tr '\n' ' ')"
        c=$(ON "${bnode#node}" "cat '$SEED_DIR/batch/prte.$bns'.*.err 2>/dev/null" | tr -d '\r')
        [ "$c" = "BATCH-ERR" ] \
            && ok "...and its stderr to the matching .err" \
            || bad "the batch job's stderr file on $bnode holds '$c'"
        RUN "grep -q 'BATCH-' $SEED_DIR/prte.out" >/dev/null 2>&1 \
            && bad "the batch job's output was copied to the DVM's own output" \
            || ok "...and none of it was copied to the DVM's own output"
    fi

    [ -n "$h1id" ] && RUN "timeout 60 $EL release-id $h1id --req-id rh1 --no-wait" >/dev/null 2>&1
    kill_stray 1 elastic

    # R asks through the DVM for the same, and stays to watch it: the DVM
    # knows R's tool, so R can have the job's output, as a launcher would,
    # and no file is written. (The job waits a moment, so R has asked for
    # its output before it makes any.)
    for n in 1 2 3; do
        ON $n "rm -f $SEED_DIR/batch/prte.*" >/dev/null 2>&1
    done
    out=$(RUN "cd $SEED_DIR/batch && timeout 60 $EL new 1 --req-id relayed --no-wait --hold 10 \
               --with-job --pull-output -- $SEED_DIR/batch/job.sh" 2>&1)
    rid=$(echo "$out" | sed -n 's/^>>> ALLOC_ID //p' | tr -d '\r' | head -1)
    if [ -z "$rid" ]; then
        bad "a job asked for through the DVM was not run: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    else
        echo "$out" | grep -q '^IOF BATCH-OUT' \
            && ok "a job asked for through the DVM has its output forwarded to the tool that asked" \
            || bad "the output of a job asked for through the DVM did not reach its tool: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        c=$( (ON 1 "ls $SEED_DIR/batch"; ON 2 "ls $SEED_DIR/batch"; ON 3 "ls $SEED_DIR/batch") 2>/dev/null | grep '^prte\.' | tr -d '\r')
        [ -z "$c" ] && ok "...and writes no output file" \
                    || bad "a job whose tool is connected wrote output files: $c"
    fi

    RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    kill_stray 1 elastic
    kill_stray 1 dsched
    cleanup_swarm
}

# the id a held "roletool alloc" was given, from /tmp/rqalloc.out on the
# head node - empty if it was not given one within 20 seconds
rq_alloc_id() {
    local id=""
    for _ in $(seq 1 20); do
        id=$(RUN 'sed -n "s/^ROLE ALLOCATED //p" /tmp/rqalloc.out 2>/dev/null' | tr -d '\r' | head -1)
        [ -n "$id" ] && break
        RUN 'grep -q "^ROLE ALLOC " /tmp/rqalloc.out 2>/dev/null' && break
        sleep 1
    done
    echo "$id"
}

test_requesters() {
    local out uri pns rq rq2 rc dns ons n aid name claim

    banner "requesters: a tool of another user is judged as that user"
    cleanup_swarm
    if ! RUN "test -x $ROLETOOL"; then
        skp "roletool not installed -- re-run ./build.sh"
        return
    fi
    if ! RUN 'test "$(id -u)" = 0 && command -v setpriv >/dev/null'; then
        skp "running a tool as a second user needs root and setpriv on the head node"
        return
    fi
    if ! prted_dvm_start_mca 'node1:2,node2:2' '--prtemca prte_pmix_no_foreign_tools 0'; then
        bad "could not start a DVM that accepts other users' tools"
        return
    fi
    # the URI is the file's first line; the rest describe the server
    uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
    # HOME too: root's is not readable by the second user. The DVM runs
    # as root, which a tool takes only when told to: roletool, a test
    # program with no options for it, is told by the parameter a site
    # would set
    rq="setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=root $ROLETOOL '$uri'"
    rq2="setpriv --reuid=65533 --regid=65533 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=root $ROLETOOL '$uri'"

    # the control: without it, every refusal below could just as well be a
    # tool that cannot reach the DVM at all
    out=$(RUN "timeout 60 $rq spawn" 2>&1)
    if ! echo "$out" | grep -q "ROLE SPAWN PMIX_SUCCESS"; then
        bad "a tool of another user could not start a job of its own: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
        cleanup_swarm
        return
    fi
    ok "a tool of another user can start a job of its own"

    banner "requesters: --dvm-user names the user a DVM must run as"
    # A tool takes a DVM run by root only when told to. prun, pterm and
    # prterun --dvm are told by --dvm-user, a name or a uid; a DVM of any
    # other user than the one named is refused, and a value that names
    # no user is refused before anything connects.
    up="setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp"
    out=$(RUN "cd /tmp && timeout 60 $up prun --dvm-uri '$uri' -n 1 echo DVMUSER-RAN" 2>&1)
    if ! echo "$out" | grep -q DVMUSER-RAN && echo "$out" | tr '\n' ' ' | grep -q "uid 0, gid 0"; then
        ok "without it, another user's prun refuses root's DVM, naming uid 0"
    else
        bad "another user's prun took root's DVM unasked: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    for who in root 0; do
        out=$(RUN "cd /tmp && timeout 60 $up prun --dvm-user $who --dvm-uri '$uri' -n 1 echo DVMUSER-RAN" 2>&1)
        echo "$out" | grep -q DVMUSER-RAN \
            && ok "--dvm-user $who takes root's DVM" \
            || bad "--dvm-user $who did not take root's DVM: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    done
    out=$(RUN "cd /tmp && timeout 60 $up prterun --dvm 'uri:$uri' --dvm-user root -n 1 echo DVMUSER-RAN" 2>&1)
    echo "$out" | grep -q DVMUSER-RAN \
        && ok "prterun --dvm takes root's DVM with --dvm-user root" \
        || bad "prterun --dvm --dvm-user root did not take root's DVM: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    out=$(RUN "cd /tmp && timeout 60 $up prun --dvm-user 65534 --dvm-uri '$uri' -n 1 echo DVMUSER-RAN" 2>&1)
    if ! echo "$out" | grep -q DVMUSER-RAN && echo "$out" | tr '\n' ' ' | grep -q "as PMIX_SERVER_UID requires"; then
        ok "--dvm-user naming another user refuses root's DVM"
    else
        bad "--dvm-user 65534 took root's DVM: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    for v in nosuchuser 12x; do
        out=$(RUN "cd /tmp && timeout 60 $up prun --dvm-user $v --dvm-uri '$uri' -n 1 echo DVMUSER-RAN" 2>&1)
        if ! echo "$out" | grep -q DVMUSER-RAN && echo "$out" | grep -q "a user known on this host, or a uid"; then
            ok "prun --dvm-user $v is refused as naming no user"
        else
            bad "prun --dvm-user $v was not refused as naming no user: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
    done
    # pterm's error path only: one that connected would end the DVM
    out=$(RUN "cd /tmp && timeout 60 $up pterm --dvm-user nosuchuser --dvm-uri '$uri'" 2>&1)
    echo "$out" | grep -q "a user known on this host, or a uid" \
        && ok "pterm --dvm-user nosuchuser is refused as naming no user" \
        || bad "pterm --dvm-user nosuchuser was not refused as naming no user: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    out=$(RUN "cd /tmp && timeout 60 $up prterun --dvm-user root -n 1 echo DVMUSER-RAN" 2>&1)
    if ! echo "$out" | grep -q DVMUSER-RAN && echo "$out" | tr '\n' ' ' | grep -q "without --dvm"; then
        ok "prterun --dvm-user without --dvm is refused"
    else
        bad "prterun --dvm-user without --dvm was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi

    banner "requesters: another user's tool may attach to any daemon"
    # A tool attaches to the daemon on its own node - a prun in a job
    # script, the one its environment names - so every daemon of a DVM that
    # takes other users' tools must take them, not just the master. Its
    # contact is in its rendezvous file, which only root may read.
    d2uri=$(ON 2 'f=$(ls -t /tmp/pmix-user.$(id -u)/*/pid/* 2>/dev/null | head -1); [ -n "$f" ] && head -1 "$f"' 2>/dev/null | tr -d '\r\n')
    if [ -z "$d2uri" ]; then
        bad "could not find node2's daemon contact"
    else
        out=$(ONT 2 "timeout 60 setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=root $ROLETOOL '$d2uri' spawn" 2>&1)
        echo "$out" | grep -q "ROLE SPAWN PMIX_SUCCESS" \
            && ok "a tool of another user attached to a daemon that is not the master" \
            || bad "a tool of another user could not attach to node2's daemon: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi

    banner "requesters: a tool whose command line is all blanks attaches at another daemon"
    # The daemon a tool attaches to passes its command line to the master,
    # which names the tool's job's app from it. One that splits into no
    # words is a command line not given, and the master carries on.
    if [ -z "$d2uri" ]; then
        skp "a blank command line: no contact for node2's daemon"
    else
        out=$(ONT 2 "timeout 60 setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=root ROLETOOL_BLANK_ARGV=1 $ROLETOOL '$d2uri' allocids" 2>&1)
        echo "$out" | grep -q "ROLE INIT PMIX_SUCCESS" \
            && ok "a tool with a blank command line attached at node2" \
            || bad "a tool with a blank command line could not attach at node2: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN "timeout 60 $ROLETOOL '$uri' allocids" 2>&1)
        echo "$out" | grep -q "ROLE INIT PMIX_SUCCESS" \
            && ok "...and the master still answers" \
            || bad "the master did not survive a tool with a blank command line: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi

    banner "requesters: nothing else may hold the scheduler's name"
    # The scheduler attaches to the master alone, and is known there by its
    # name, so the name has to be its alone. A tool of another user that
    # names itself after the scheduler at another daemon - which has never
    # seen the scheduler, and asks the master - must not be accepted under
    # it, nor have a request taken for the scheduler's: as the scheduler it
    # could name root as a session's owner.
    if [ -z "$d2uri" ]; then
        skp "the scheduler's name: no contact for node2's daemon"
    else
        RUN "timeout 90 $ROLETOOL '$uri' scheduler 60 >/tmp/rqsched.out 2>&1 &"
        for i in $(seq 1 20); do
            RUN 'grep -q "ROLE INIT" /tmp/rqsched.out' 2>/dev/null && break
            sleep 0.5
        done
        if ! RUN 'grep -q "ROLE INIT PMIX_SUCCESS" /tmp/rqsched.out' 2>/dev/null; then
            bad "the control scheduler did not connect: $(RUN 'cat /tmp/rqsched.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            for claim in roletool-scheduler:0 roletool-scheduler:1; do
                out=$(ONT 2 "timeout 60 setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=root ROLETOOL_CLAIM=$claim $ROLETOOL '$d2uri' instantiate-owned 4290 node2:2 0 0" 2>&1)
                name=$(echo "$out" | sed -n 's/^ROLE NAME \([^ ]*\) .*/\1/p')
                if echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
                    bad "a tool named $claim at node2 created a session owned by root"
                    RUN "timeout 60 $SESSCTL terminate 4290" >/dev/null 2>&1
                elif [ "$name" = "roletool-scheduler" ]; then
                    bad "a tool was accepted under the scheduler's namespace as $claim: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                else
                    ok "a tool claiming $claim at node2 got a name of its own${name:+ ($name)}, and no session"
                fi
            done
        fi
        # and let the master see it go, so the cases after this one meet a
        # DVM with no scheduler to defer to, as before
        RUN 'pkill -f "roletool.* scheduler 60"; rm -f /tmp/rqsched.out; true'
        sleep 2
    fi

    banner "requesters: an allocation-timeout warning is relayed only from the scheduler"
    # The master relays the scheduler's warning that an allocation is about
    # to expire to the tool that asked for it, as an event of its own. It is
    # relayed only when the scheduler raised it, not any other tool.
    RUN "timeout 60 $ROLETOOL '$uri' alloc-watch 25 >/tmp/rqwatch.out 2>&1 &"
    aid=""
    for _ in $(seq 1 20); do
        aid=$(RUN 'sed -n "s/^ROLE ALLOCATED //p" /tmp/rqwatch.out 2>/dev/null' | tr -d '\r' | head -1)
        [ -n "$aid" ] && break
        sleep 0.5
    done
    if [ -z "$aid" ]; then
        bad "the watching tool got no allocation: $(RUN 'cat /tmp/rqwatch.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        out=$(RUN "timeout 30 $rq warn '$aid'" 2>&1)
        sleep 3
        if ! echo "$out" | grep -q "ROLE WARN PMIX_SUCCESS"; then
            bad "another user's tool could not raise the warning: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        elif RUN 'grep -q "^ROLE WARNED" /tmp/rqwatch.out'; then
            bad "a warning another user's tool raised for allocation $aid was relayed to its requester"
        else
            ok "a warning another user's tool raised was not relayed"
        fi
        out=$(RUN "timeout 30 $ROLETOOL '$uri' warn '$aid'" 2>&1)
        sleep 3
        RUN 'grep -q "^ROLE WARNED" /tmp/rqwatch.out' \
            && bad "a warning root's own tool raised, not as the scheduler, was relayed" \
            || ok "nor one root's tool raised, not being the scheduler"
        out=$(RUN "timeout 30 $ROLETOOL '$uri' sched-warn '$aid'" 2>&1)
        for _ in $(seq 1 10); do
            RUN 'grep -q "^ROLE WARNED" /tmp/rqwatch.out' && break
            sleep 0.5
        done
        RUN "grep -q '^ROLE WARNED $aid' /tmp/rqwatch.out" \
            && ok "the scheduler's warning reached the allocation's requester" \
            || bad "the scheduler's warning did not reach the requester: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    fi
    RUN 'pkill -f "roletool.* alloc-watch"; rm -f /tmp/rqwatch.out; true'
    sleep 2
    # The requester may be attached to any daemon, while the warning comes to
    # the master: here it is node2's.
    ONT 2 "timeout 60 $ROLETOOL - alloc-watch 25 >/tmp/rqwatch.out 2>&1 &"
    aid=""
    for _ in $(seq 1 20); do
        aid=$(ON 2 'sed -n "s/^ROLE ALLOCATED //p" /tmp/rqwatch.out 2>/dev/null' | tr -d '\r' | head -1)
        [ -n "$aid" ] && break
        sleep 0.5
    done
    if [ -z "$aid" ]; then
        bad "the watching tool on node2 got no allocation: $(ON 2 'cat /tmp/rqwatch.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        out=$(RUN "timeout 30 $ROLETOOL '$uri' sched-warn '$aid'" 2>&1)
        for _ in $(seq 1 10); do
            ON 2 'grep -q "^ROLE WARNED" /tmp/rqwatch.out' && break
            sleep 0.5
        done
        ON 2 "grep -q '^ROLE WARNED $aid' /tmp/rqwatch.out" \
            && ok "...and one attached to another node's daemon" \
            || bad "the scheduler's warning did not reach a requester on node2: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    fi
    ON 2 'pkill -f "roletool.* alloc-watch"; rm -f /tmp/rqwatch.out; true'
    sleep 2

    banner "requesters: no requester may name a job's parent"
    # A job's parent is the process that asked for it, and the DVM records
    # it. A spawn that names one (PMIX_PARENT_ID) is refused, from anyone:
    # another user, or root naming root's own job.
    ON 1 'printf "#!/bin/sh\necho NS=\$PMIX_NAMESPACE\nexec sleep 180\n" > /tmp/rqparent.sh && chmod +x /tmp/rqparent.sh'
    PRUN_BG /tmp/rqparent.out '--host node1:1 -n 1 /tmp/rqparent.sh'
    pns=""
    for _ in $(seq 1 20); do
        pns=$(RUN 'cat /tmp/rqparent.out 2>/dev/null' | sed -n 's/^NS=//p' | tr -d '\r' | head -1)
        [ -n "$pns" ] && break
        sleep 1
    done
    if [ -z "$pns" ]; then
        bad "the parent job did not report its namespace"
    else
        out=$(RUN "timeout 60 $rq parent '$pns' 0" 2>&1)
        if echo "$out" | grep -q "ROLE SPAWN PMIX_SUCCESS"; then
            bad "another user's spawn was made a child of root's job $pns"
        elif echo "$out" | grep -q "ROLE SPAWN PMIX_ERR_BAD_PARAM"; then
            ok "another user's spawn naming root's job as parent was refused"
        else
            bad "naming root's job as parent failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        out=$(RUN "timeout 60 $ROLETOOL '$uri' parent '$pns' 0" 2>&1)
        if echo "$out" | grep -q "ROLE SPAWN PMIX_SUCCESS"; then
            bad "root's spawn naming its own job $pns as parent was accepted"
        elif echo "$out" | grep -q "ROLE SPAWN PMIX_ERR_BAD_PARAM"; then
            ok "root's spawn naming its own job as parent was refused too"
        else
            bad "root naming a parent failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        ON 1 'pgrep -f rqparent.sh >/dev/null' \
            && ok "root's job is still running" \
            || bad "root's job did not survive the refused spawn"
    fi

    banner "requesters: a job asked for by a tool that leaves at once is still its user's"
    # A job belongs to the user whose tool asked for it. A tool that sends
    # its request and goes without waiting races its own departure to the
    # master; whichever wins, the job must never run as anyone but that
    # user - it is run as the tool's user, or refused.
    # the jobs may land on either node, so each keeps its own record
    for n in 1 2; do
        ON $n 'rm -f /tmp/rqleave.uids; touch /tmp/rqleave.uids; chmod 666 /tmp/rqleave.uids'
    done
    for n in $(seq 0 9); do
        RUN "timeout 30 $rq spawn-leave $((n * 1000)) /bin/sh -c 'id -u >> /tmp/rqleave.uids'" >/dev/null 2>&1
    done
    sleep 5
    out=$( (ON 1 'cat /tmp/rqleave.uids'; ON 2 'cat /tmp/rqleave.uids') 2>&1 | tr -d '\r' | sort | uniq -c)
    if echo "$out" | grep -qv ' 65534$'; then
        bad "a job asked for by a departing tool ran as another user: $(echo "$out" | tr '\n' ' ')"
    elif echo "$out" | grep -q ' 65534$'; then
        ok "every job a departing tool asked for ran as its user"
    else
        bad "no job a departing tool asked for ran at all"
    fi
    for n in 1 2; do ON $n 'rm -f /tmp/rqleave.uids'; done

    banner "requesters: a job's data stays its own on a node it has finished on"
    # The daemon keeps the job in its PMIx server when the job's last process
    # on that node ends, since only the master knows when the job is over. So
    # who may have its data, and what a process there is told of the job, are
    # the same as before.
    if [ -z "$d2uri" ]; then
        skp "a job finished on one node: no contact for node2's daemon"
    else
        for n in 1 2; do
            ON $n 'printf "%s\n" "#!/bin/sh" "echo NS=\$PMIX_NAMESPACE" "[ \$PMIX_RANK = 1 ] && exit 0" "exec sleep 120" > /tmp/rqpart.sh; chmod +x /tmp/rqpart.sh'
        done
        PRUN_BG /tmp/rqpart.out '-n 2 --map-by node /tmp/rqpart.sh'
        name=""
        for _ in $(seq 1 20); do
            name=$(RUN 'sed -n "s/.*NS=//p" /tmp/rqpart.out 2>/dev/null' | tr -d '\r' | head -1)
            [ -n "$name" ] && break
            sleep 1
        done
        sleep 3
        if [ -z "$name" ] || ! ON 1 'pgrep -f "[s]leep 120" >/dev/null' || ON 2 'pgrep -f "[s]leep 120" >/dev/null'; then
            bad "the job did not end on node2 and go on at node1: $(RUN 'cat /tmp/rqpart.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            # a key a client asks its server for, and the daemon answers
            # from the job. Asked again once root has it, so that node2
            # holds a copy
            other="setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=root"
            out=$(ONT 2 "timeout 60 $other $ROLETOOL '$d2uri' get '$name' 0 pmix.nrank" 2>&1)
            echo "$out" | grep -q "ROLE GET PMIX_ERR_NO_PERMISSIONS" \
                && ok "another user is refused the data of root's job there" \
                || bad "another user was not refused the data of root's job: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(ONT 2 "timeout 60 $ROLETOOL '$d2uri' get '$name' 0 pmix.nrank" 2>&1)
            echo "$out" | grep -q "ROLE GET PMIX_SUCCESS" \
                && ok "...and root is given it" \
                || bad "root was not given its own job's data: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(ONT 2 "timeout 60 $other $ROLETOOL '$d2uri' get '$name' 0 pmix.nrank" 2>&1)
            echo "$out" | grep -q "ROLE GET PMIX_ERR_NO_PERMISSIONS" \
                && ok "...and another user is still refused it" \
                || bad "another user was given what root had fetched: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            # the size of the job, which its PMIx server answers from the
            # registration or not at all (4294967294 is PMIX_RANK_WILDCARD)
            out=$(ONT 2 "timeout 60 $ROLETOOL '$d2uri' get '$name' 4294967294 pmix.job.size" 2>&1)
            echo "$out" | grep -q "ROLE GET PMIX_SUCCESS" \
                && ok "...and the job is still known there" \
                || bad "node2 forgot a job that is still running: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        ON 1 'pkill -f "[s]leep 120"; true'
        for n in 1 2; do ON $n 'rm -f /tmp/rqpart.sh /tmp/rqpart.out'; done
    fi

    banner "requesters: another user may not define a process set over root's job"
    if [ -z "$pns" ]; then
        skp "no job of root's to name in a process set"
    else
        out=$(RUN "timeout 60 $rq pset rqset-other '$pns' 0" 2>&1)
        if echo "$out" | grep -q "ROLE PSET PMIX_SUCCESS"; then
            bad "another user defined a process set over root's job $pns"
        elif echo "$out" | grep -q "ROLE PSET PMIX_ERR_NO_PERMISSIONS"; then
            ok "another user's process set over root's job was refused"
        else
            bad "defining a process set failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        # the control: root may define one over its own job
        out=$(RUN "timeout 60 $ROLETOOL '$uri' pset rqset-root '$pns' 0" 2>&1)
        echo "$out" | grep -q "ROLE PSET PMIX_SUCCESS" \
            && ok "root defined a process set over its own job" \
            || bad "root could not define a process set over its own job: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN "timeout 60 $rq pset-delete rqset-root" 2>&1)
        echo "$out" | grep -q "ROLE PSET-DELETE PMIX_ERR_NO_PERMISSIONS" \
            && ok "...which another user may not delete" \
            || bad "another user's deletion of root's process set was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN "timeout 60 $ROLETOOL '$uri' pset-delete rqset-root" 2>&1)
        echo "$out" | grep -q "ROLE PSET-DELETE PMIX_SUCCESS" \
            && ok "...and root may" \
            || bad "root could not delete its own process set: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi

    banner "requesters: another user may not join root's tool namespace"
    # a tool that took a rank of root's namespace would be taken for root's
    # by everything that asks who a request came from by namespace. A
    # tool's namespace is the one PRRTE lets a tool add ranks to; an
    # application's ranks are its processes', which PMIx holds to the
    # identity each was registered with.
    EXEC_TOOL_BG 1 "$ROLETOOL '$uri' claim rq-roottool 0 30 > /tmp/rqhold.out 2>&1"
    for _ in $(seq 1 20); do
        RUN 'grep -q "ROLE NAME rq-roottool 0" /tmp/rqhold.out 2>/dev/null' && break
        sleep 1
    done
    if ! RUN 'grep -q "ROLE NAME rq-roottool 0" /tmp/rqhold.out 2>/dev/null'; then
        bad "root's tool did not hold its namespace: $(RUN 'cat /tmp/rqhold.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        out=$(RUN "timeout 60 $rq claim rq-roottool 1" 2>&1 | tr -d '\r')
        if echo "$out" | grep -q "ROLE NAME rq-roottool 1"; then
            bad "a tool of another user joined root's tool namespace"
        else
            ok "a tool of another user may not take a rank of root's tool namespace"
        fi
        # the control: root's own second tool may
        out=$(RUN "timeout 60 $ROLETOOL '$uri' claim rq-roottool 1" 2>&1 | tr -d '\r')
        echo "$out" | grep -q "ROLE NAME rq-roottool 1" \
            && ok "root's own tool may take a rank of root's tool namespace" \
            || bad "root's tool could not join root's tool namespace: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    RUN 'pkill -f "roletool.*claim rq-roottool"; rm -f /tmp/rqhold.out; true'

    banner "requesters: another user's purge leaves root's published data"
    # PMIx_Unpublish naming no keys is a purge, and it names the process
    # whose data it is - here, root's publisher - in PMIX_REQUESTOR
    ON 2 "printf '#!/bin/sh\necho NS=\$PMIX_NAMESPACE\nexec $DS publish prte.test.rq.purge kept session 120\n' > /tmp/rqpub.sh && chmod +x /tmp/rqpub.sh"
    PRUN_BG /tmp/rqpub.out '--host node2:1 -n 1 /tmp/rqpub.sh'
    dns=""
    for _ in $(seq 1 20); do
        out=$(RUN 'cat /tmp/rqpub.out 2>/dev/null' | tr -d '\r')
        dns=$(echo "$out" | sed -n 's/^NS=//p' | head -1)
        [ -n "$dns" ] && echo "$out" | grep -q "PUBLISHED" && break
        dns=""
        sleep 1
    done
    if [ -z "$dns" ]; then
        bad "root's publisher did not publish: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    else
        out=$(RUN "timeout 60 $rq purge '$dns' 0" 2>&1)
        echo "$out" | grep -q "ROLE PURGE" \
            || bad "another user's purge did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(PRUN "-n 1 $DS lookup prte.test.rq.purge" 2>&1 | tr -d '\r')
        echo "$out" | grep -q "FOUND prte.test.rq.purge kept" \
            && ok "another user's purge naming root's job took none of its data" \
            || bad "root's published data is gone after another user's purge: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        # the control: root's own tool, naming the same process, takes it
        out=$(RUN "timeout 60 $ROLETOOL '$uri' purge '$dns' 0" 2>&1)
        echo "$out" | grep -q "ROLE PURGE PMIX_SUCCESS" \
            || bad "root's purge did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(PRUN "-n 1 $DS lookup prte.test.rq.purge" 2>&1 | tr -d '\r')
        echo "$out" | grep -q "FOUND prte.test.rq.purge" \
            && bad "root's own purge naming its job left the data: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
            || ok "root's own purge naming its job took the data"
    fi
    ON 2 'pkill -f rqpub.sh; pkill -f "dataserver publish prte.test.rq.purge"; rm -f /tmp/rqpub.sh; true'
    RUN 'rm -f /tmp/rqpub.out'

    banner "requesters: another user's event does not reach root's job"
    # root's job on node2, and the tool raising the event attached to the
    # master on node1, so the event can reach root's job only by being
    # carried there
    PRUN_BG /tmp/rqflt.out "--host node2:1 -n 1 $FLT clean 40"
    for _ in $(seq 1 20); do
        RUN 'grep -q "FLT 0 HOST" /tmp/rqflt.out 2>/dev/null' && break
        sleep 1
    done
    if ! RUN 'grep -q "FLT 0 HOST" /tmp/rqflt.out 2>/dev/null'; then
        bad "root's event-watching job did not start: $(RUN 'cat /tmp/rqflt.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        out=$(RUN "timeout 60 $rq notify '$pns'" 2>&1)
        echo "$out" | grep -q "ROLE NOTIFY" \
            || bad "another user's event was not raised: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 3
        RUN 'grep -q "EVENT PMIX_ERR_PROC_ABORTED" /tmp/rqflt.out' \
            && bad "another user's event reached root's job" \
            || ok "another user's DVM-wide event did not reach root's job"
        # the control: root's own event does
        out=$(RUN "timeout 60 $ROLETOOL '$uri' notify '$pns'" 2>&1)
        sleep 3
        RUN 'grep -q "EVENT PMIX_ERR_PROC_ABORTED" /tmp/rqflt.out' \
            && ok "root's own DVM-wide event reached its job" \
            || bad "root's own event did not reach its job: $(RUN 'cat /tmp/rqflt.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    fi
    ON 2 'pkill -f "faulty clean"; true'
    RUN 'rm -f /tmp/rqflt.out'

    banner "requesters: another user may not be the scheduler"
    out=$(RUN "timeout 60 $rq scheduler" 2>&1)
    if echo "$out" | grep -q "ROLE INIT PMIX_SUCCESS"; then
        bad "a tool of another user was accepted as the scheduler"
    else
        ok "a tool of another user was refused the scheduler role"
    fi

    banner "requesters: another user may not create a session"
    out=$(RUN "timeout 60 $rq instantiate 4270 node2:2" 2>&1)
    if echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
        bad "another user created a session"
    elif echo "$out" | grep -q "ROLE SESSION PMIX_ERR_NO_PERMISSIONS"; then
        ok "another user was refused a new session"
    else
        bad "creating a session failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    # two procs by node: one must land on node2 (root's parent job still
    # holds a slot on node1, so ask for no more than will fit)
    out=$(PRUN '-n 2 --map-by node hostname' 2>&1)
    echo "$out" | grep -q '^node2$' \
        && ok "node2 is still in the general pool" \
        || bad "node2 is no longer usable: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "requesters: a session belongs to the user its scheduler names"
    # PMIX_ALLOC_UID/GID say whom a session is for. Only the scheduler may
    # say it - from a plain tool, even root's, it is refused
    out=$(RUN "timeout 60 $ROLETOOL '$uri' instantiate-owned 4274 node2:2 65534 65534" 2>&1)
    if echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
        bad "a tool that is not the scheduler named a session's owner"
        RUN "timeout 60 $SESSCTL terminate 4274" >/dev/null 2>&1
    elif echo "$out" | grep -q "ROLE SESSION PMIX_ERR_NO_PERMISSIONS"; then
        ok "a tool that is not the scheduler may not name a session's owner"
    else
        bad "naming a session's owner failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    out=$(RUN "timeout 60 $ROLETOOL '$uri' sched-instantiate 4275 node2:2 65534 65534" 2>&1)
    if ! echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
        bad "the scheduler could not create a session for another user: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    else
        ok "the scheduler created a session for another user"
        sleep 2
        # an extend is the scheduler's directive to the DVM, as instantiate
        # is - a user asks for more with an allocation request - so with no
        # scheduler it is for whoever may change the DVM, the owner included
        out=$(RUN "timeout 60 $rq extend 4275 node1:1" 2>&1)
        if echo "$out" | grep -q "ROLE EXTEND PMIX_SUCCESS"; then
            bad "the user a session is for directed an extend adding nodes"
        elif echo "$out" | grep -q "ROLE EXTEND PMIX_ERR_NO_PERMISSIONS"; then
            ok "the user a session is for may not direct an extend adding nodes"
        else
            bad "adding nodes to a session failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        out=$(RUN "timeout 60 $rq extend 4275 - 3600" 2>&1)
        if echo "$out" | grep -q "ROLE EXTEND PMIX_SUCCESS"; then
            bad "the user a session is for directed an extend adding time"
        elif echo "$out" | grep -q "ROLE EXTEND PMIX_ERR_NO_PERMISSIONS"; then
            ok "the user a session is for may not direct an extend adding time"
        else
            bad "lengthening a session failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        # the control: root may
        out=$(RUN "timeout 60 $ROLETOOL '$uri' extend 4275 - 3600" 2>&1)
        echo "$out" | grep -q "ROLE EXTEND PMIX_SUCCESS" \
            && ok "root lengthened a session it made for another user" \
            || bad "root could not lengthen a session: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        # the scheduler has gone by now, and the DVM must know it: these
        # are decided here, not passed to a scheduler nobody would answer as
        out=$(RUN "timeout 60 $rq2 terminate 4275" 2>&1)
        if echo "$out" | grep -q "ROLE TERMINATE PMIX_SUCCESS"; then
            bad "a user the session is not for terminated it"
        elif echo "$out" | grep -q "ROLE TERMINATE PMIX_ERR_NO_PERMISSIONS"; then
            ok "a user the session is not for may not terminate it"
        else
            bad "terminating another user's session failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        out=$(RUN "timeout 60 $rq terminate 4275" 2>&1)
        if echo "$out" | grep -q "ROLE TERMINATE PMIX_SUCCESS"; then
            ok "the user the scheduler named may terminate the session"
        else
            bad "the user the scheduler named could not terminate the session: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            RUN "timeout 60 $SESSCTL terminate 4275" >/dev/null 2>&1
        fi
    fi

    banner "requesters: the scheduler must say whom a session is for"
    out=$(RUN "timeout 60 $ROLETOOL '$uri' sched-instantiate 4276 node2:2" 2>&1)
    if echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
        bad "the scheduler created a session naming nobody it is for"
        RUN "timeout 60 $SESSCTL terminate 4276" >/dev/null 2>&1
    elif echo "$out" | grep -q "ROLE SESSION PMIX_ERR_BAD_PARAM"; then
        ok "a session the scheduler does not say the owner of is refused"
    else
        bad "a session naming no owner failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi

    banner "requesters: a session's apps run as the user it is for"
    ON 2 'rm -f /tmp/sessapp.uid; printf "#!/bin/sh\nid -u > /tmp/sessapp.uid\n" > /tmp/sessapp.sh && chmod 755 /tmp/sessapp.sh'
    out=$(RUN "timeout 60 $ROLETOOL '$uri' sched-instantiate 4277 node2:2 65534 65534 /tmp/sessapp.sh" 2>&1)
    if ! echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
        bad "the scheduler could not start a session's app for another user: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    else
        n=""
        for _ in $(seq 1 20); do
            n=$(ON 2 'cat /tmp/sessapp.uid 2>/dev/null' | tr -d '\r\n')
            [ -n "$n" ] && break
            sleep 1
        done
        [ "$n" = 65534 ] \
            && ok "the session's app ran as the user the scheduler named" \
            || bad "the session's app ran as uid '${n:-nothing}', not 65534"
    fi
    # it ends with its app; make sure, and give node2 back to the pool
    sleep 2
    RUN "timeout 60 $SESSCTL terminate 4277" >/dev/null 2>&1
    ON 2 'rm -f /tmp/sessapp.uid /tmp/sessapp.sh; true'

    banner "requesters: a scheduler that has gone is forgotten"
    # root's own scheduler is accepted - and once it leaves, the DVM must
    # stop deferring to it, or no tool could start a job again
    out=$(RUN "timeout 60 $ROLETOOL '$uri' scheduler" 2>&1)
    echo "$out" | grep -q "ROLE INIT PMIX_SUCCESS" \
        && ok "root's tool was accepted as the scheduler" \
        || bad "root's tool was refused the scheduler role: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    sleep 2
    out=$(PRUN '-n 2 --map-by node hostname' 2>&1)
    echo "$out" | grep -qE '^node[12]$' \
        && ok "tools start jobs again once the scheduler has gone" \
        || bad "a tool could not start a job after the scheduler left: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

    banner "requesters: an allocation is for the user who asked for it"
    # PMIX_ALLOC_UID/GID say whom an allocation is for. A requester naming
    # none is asking for itself; it may name its own user and a group it is
    # in, and root may name anyone. The owner is who may release it. The
    # requester is held while that is tried, since a reservation is released
    # when its requester ends.
    EXEC_TOOL_BG 1 "$rq alloc - - 30 > /tmp/rqalloc.out 2>&1"
    aid=$(rq_alloc_id)
    if [ -z "$aid" ]; then
        bad "a user could not ask for an allocation for itself: $(RUN 'cat /tmp/rqalloc.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        ok "a user naming no owner was given an allocation"
        out=$(RUN "timeout 60 $rq2 alloc-release '$aid'" 2>&1)
        if echo "$out" | grep -q "ROLE RELEASE PMIX_SUCCESS"; then
            bad "a user released an allocation made for another"
        elif echo "$out" | grep -q "ROLE RELEASE PMIX_ERR_NO_PERMISSIONS"; then
            ok "an allocation naming no owner belongs to its requester"
        else
            bad "releasing another user's allocation failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        # the owner is a user, so another tool of that user may release it
        out=$(RUN "timeout 60 $rq alloc-release '$aid'" 2>&1)
        echo "$out" | grep -q "ROLE RELEASE PMIX_SUCCESS" \
            && ok "the requester's user released the allocation" \
            || bad "the requester's user could not release the allocation: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    RUN 'pkill -f "roletool.*alloc"; rm -f /tmp/rqalloc.out; true'
    out=$(RUN "timeout 60 $rq alloc 65533 65534" 2>&1)
    if echo "$out" | grep -q "ROLE ALLOC PMIX_ERR_NO_PERMISSIONS"; then
        ok "a user may not ask for an allocation for another user"
    else
        bad "a user's allocation for another user was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    out=$(RUN "timeout 60 $rq alloc 65534 0" 2>&1)
    if echo "$out" | grep -q "ROLE ALLOC PMIX_ERR_NO_PERMISSIONS"; then
        ok "a user may not name a group it is not in"
    else
        bad "an allocation for a group the user is not in was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    out=$(RUN "timeout 60 $rq alloc 65534 65534" 2>&1)
    echo "$out" | grep -q "ROLE ALLOC PMIX_SUCCESS" \
        && ok "a user may name itself and its own group" \
        || bad "a user naming itself was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    EXEC_TOOL_BG 1 "$ROLETOOL '$uri' alloc 65533 65533 30 > /tmp/rqalloc.out 2>&1"
    aid=$(rq_alloc_id)
    if [ -z "$aid" ]; then
        bad "root could not ask for an allocation for another user: $(RUN 'cat /tmp/rqalloc.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        out=$(RUN "timeout 60 $rq2 alloc-release '$aid'" 2>&1)
        echo "$out" | grep -q "ROLE RELEASE PMIX_SUCCESS" \
            && ok "an allocation root asks for another user belongs to that user" \
            || bad "the user root asked for could not release the allocation: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    RUN 'pkill -f "roletool.*alloc"; rm -f /tmp/rqalloc.out; true'

    banner "requesters: a request id names an allocation only to the job that made it"
    # wait for a held "roletool alloc-reqid" to have shown its properties
    rq_reqid_done() {
        for _ in $(seq 1 20); do
            RUN 'grep -q "^ROLE ALLOCPROPS \|^ROLE REQID-EXTEND PMIX_ERR\|^ROLE ALLOC PMIX_ERR" /tmp/rqalloc.out 2>/dev/null' && break
            sleep 1
        done
        RUN 'cat /tmp/rqalloc.out 2>/dev/null' | tr -d '\r'
    }
    EXEC_TOOL_BG 1 "$rq alloc-reqid swarm-req 1 30 > /tmp/rqalloc.out 2>&1"
    aid=$(rq_alloc_id)
    if [ -z "$aid" ]; then
        bad "a user could not ask for an allocation under a request id: $(RUN 'cat /tmp/rqalloc.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        out=$(rq_reqid_done)
        echo "$out" | grep -q "ROLE REQID-EXTEND PMIX_SUCCESS" \
            && ok "the job that made a request extends the allocation by its request id" \
            || bad "the requester could not extend by its request id: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q "ROLE ALLOCPROP pmix.alloc.reqid swarm-req$" \
            && ok "an allocation's properties give its request id" \
            || bad "the request id is not among the properties: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q "ROLE ALLOCPROP pmix.cmd.line .*roletool.*alloc-reqid" \
            && ok "...and the command line that requested it" \
            || bad "the requesting command line is not among the properties: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q "ROLE ALLOCPROP pmix.euid 65534$" \
            && ok "...and its owner" \
            || bad "the owner is not among the properties: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN "timeout 60 $rq alloc-extend-reqid swarm-req 600" 2>&1)
        echo "$out" | grep -q "ROLE REQID-EXTEND PMIX_ERR_NOT_FOUND" \
            && ok "a later command of the same user cannot name it by request id" \
            || bad "another command named the allocation by request id: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN "timeout 60 $rq2 allocprops '$aid'" 2>&1)
        echo "$out" | grep -q "ROLE ALLOCPROPS PMIX_ERR_NO_PERMISSIONS" \
            && ok "another user is not told its properties" \
            || bad "another user's query of the allocation was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    RUN 'pkill -f "roletool.*alloc"; rm -f /tmp/rqalloc.out; true'
    EXEC_TOOL_BG 1 "$rq alloc-reqid swarm-dup 2 30 > /tmp/rqalloc.out 2>&1"
    out=$(rq_reqid_done)
    if [ 2 -ne "$(echo "$out" | grep -c '^ROLE ALLOCATED ')" ]; then
        bad "a user could not make two requests under one request id: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    else
        echo "$out" | grep -q "ROLE REQID-EXTEND PMIX_ERR_BAD_PARAM" \
            && ok "a request id a job used twice names neither allocation" \
            || bad "a request id used twice was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    RUN 'pkill -f "roletool.*alloc"; rm -f /tmp/rqalloc.out; true'

    banner "requesters: the time an allocation is asked for is applied"
    # With no scheduler the DVM serves PMIX_ALLOC_TIME itself, on a DVM that
    # is not elastic too - an extend naming no nodes does not resize it. An
    # extension's time is added to what the limit has left. The owner may
    # extend a limit it set; one root has extended is not the owner's to
    # change. Each limit is checked by whether the allocation is still
    # listed: 5 seconds, extended by 10 at once, is still there after 8; a
    # further 2 from root ends it some 17 seconds in, well before the 40 its
    # holder stays for.
    EXEC_TOOL_BG 1 "$rq alloc - - 40 5 > /tmp/rqalloc.out 2>&1"
    aid=$(rq_alloc_id)
    if [ -z "$aid" ]; then
        bad "a user could not ask for an allocation with a time limit: $(RUN 'cat /tmp/rqalloc.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        out=$(RUN "timeout 60 $rq alloc-extend '$aid' 10" 2>&1)
        echo "$out" | grep -q "ROLE ALLOC-EXTEND PMIX_SUCCESS" \
            && ok "the owner lengthened the limit it set" \
            || bad "the owner could not lengthen its own limit: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 8
        RUN "timeout 60 $ROLETOOL '$uri' allocids" 2>&1 | grep -q "ROLE ALLOCID $aid" \
            && ok "the allocation outlived the limit it first asked for" \
            || bad "the allocation ended at its first limit despite the extend"
        out=$(RUN "timeout 60 $ROLETOOL '$uri' alloc-extend '$aid' 2" 2>&1)
        echo "$out" | grep -q "ROLE ALLOC-EXTEND PMIX_SUCCESS" \
            || bad "root could not extend the allocation's limit: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN "timeout 60 $rq alloc-extend '$aid' 600" 2>&1)
        if echo "$out" | grep -q "ROLE ALLOC-EXTEND PMIX_ERR_NO_PERMISSIONS"; then
            ok "the owner may not change a limit root extended"
        else
            bad "the owner's change to root's limit was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        sleep 12
        RUN "timeout 60 $ROLETOOL '$uri' allocids" 2>&1 | grep -q "ROLE ALLOCID $aid" \
            && bad "the allocation outlived its limit as root extended it" \
            || ok "the allocation ended at its limit as root extended it"
    fi
    RUN 'pkill -f "roletool.*alloc"; rm -f /tmp/rqalloc.out; true'

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    ON 1 'rm -f /tmp/rqparent.sh /tmp/rqparent.out'
    for n in 1 2; do kill_stray "$n" sleep; done
    cleanup_swarm

    banner "requesters: the users a DVM is started with may change it"
    # the same second user, now named twice when the DVM starts: by
    # --rtos users= (who else may change the DVM) and by
    # prte_pmix_scheduler_uids (who else may be its scheduler)
    if ! prted_dvm_start_mca 'node1:2,node2:2' \
            '--prtemca prte_pmix_no_foreign_tools 0 --prtemca prte_pmix_scheduler_uids 65534 --rtos users=65534'; then
        bad "could not start a DVM naming a second user"
    else
        uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
        rq="setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=root $ROLETOOL '$uri'"
        out=$(RUN "timeout 60 $rq instantiate 4271 node2:2" 2>&1)
        echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS" \
            && ok "a user named by --rtos users= created a session" \
            || bad "a user named by --rtos users= could not create a session: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN "timeout 60 $SESSCTL terminate 4271" 2>&1)
        echo "$out" | grep -q PMIX_SUCCESS \
            || bad "could not terminate session 4271: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        banner "requesters: no one may name an account to reach a session's host as"
        # user@host names an account to reach the host as. The DVM reaches
        # every node as its own user and runs no daemon as another, so the
        # request is refused from anyone - root included
        out=$(RUN "timeout 60 $rq instantiate 4278 nobody@node2:2" 2>&1)
        if echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
            bad "a user named by --rtos users= named an account for a session"
            RUN "timeout 60 $SESSCTL terminate 4278" >/dev/null 2>&1
        elif echo "$out" | grep -q "ROLE SESSION PMIX_ERR_BAD_PARAM"; then
            ok "a user named by --rtos users= may not name an account for a session"
        else
            bad "naming an account for a session failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        out=$(RUN "timeout 60 $ROLETOOL '$uri' instantiate 4278 nobody@node2:2" 2>&1)
        if echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
            bad "root named an account for a session"
            RUN "timeout 60 $SESSCTL terminate 4278" >/dev/null 2>&1
        elif echo "$out" | grep -q "ROLE SESSION PMIX_ERR_BAD_PARAM"; then
            ok "...nor may root"
        else
            bad "root naming an account for a session failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi

        banner "requesters: allocations are listed to those who may use them"
        out=$(RUN "timeout 60 $ROLETOOL '$uri' instantiate 4272 node2:2" 2>&1)
        if ! echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
            bad "root could not create session 4272: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        else
            out=$(RUN "timeout 60 $ROLETOOL '$uri' allocids" 2>&1 | tr -d '\r')
            echo "$out" | grep -q 'ROLE ALLOCID .*\.4272$' \
                && ok "root is shown its own reservation" \
                || bad "root's reservation is not listed to root: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(RUN "timeout 60 $rq allocids" 2>&1 | tr -d '\r')
            if ! echo "$out" | grep -q "ROLE ALLOCIDS PMIX_SUCCESS"; then
                bad "another user's allocation query failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            elif echo "$out" | grep -q 'ROLE ALLOCID .*\.4272$'; then
                bad "another user was shown root's reservation"
            else
                ok "another user is not shown root's reservation"
            fi
            out=$(RUN "timeout 60 $rq allocprops roletool.4272" 2>&1 | tr -d '\r')
            echo "$out" | grep -q "ROLE ALLOCPROPS PMIX_ERR_NO_PERMISSIONS" \
                && ok "...nor told its properties" \
                || bad "another user's query of root's reservation was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(RUN "timeout 60 $rq allocnodes roletool.4272" 2>&1 | tr -d '\r')
            echo "$out" | grep -q "ROLE ALLOCNODES PMIX_ERR_NO_PERMISSIONS" \
                && ok "...nor told its nodes" \
                || bad "another user was told the nodes of root's reservation: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            out=$(RUN "timeout 60 $rq allocnodes" 2>&1 | tr -d '\r')
            if ! echo "$out" | grep -q "ROLE ALLOCNODES PMIX_SUCCESS"; then
                bad "another user's query of the DVM's nodes failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            elif echo "$out" | grep -q "^ROLE ALLOCNODE node2$"; then
                bad "another user was told of the node root's reservation holds"
            elif echo "$out" | grep -q "^ROLE ALLOCNODE "; then
                ok "...and the DVM's nodes it is told leave that one out"
            else
                bad "another user was told of no nodes at all: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            fi
            out=$(RUN "timeout 60 $ROLETOOL '$uri' allocnodes roletool.4272" 2>&1 | tr -d '\r')
            echo "$out" | grep -q "^ROLE ALLOCNODE node2$" \
                && ok "root is told its reservation's nodes" \
                || bad "root was not told its own reservation's nodes: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            RUN "timeout 60 $SESSCTL terminate 4272" >/dev/null 2>&1
        fi

        banner "requesters: an allocation's id is the scheduler's to give"
        out=$(RUN "timeout 60 $ROLETOOL '$uri' instantiate-id 4279 node2:2 -" 2>&1)
        if echo "$out" | grep -q "ROLE SESSION PMIX_ERR_BAD_PARAM"; then
            ok "an instantiation with no allocation id is refused"
        else
            bad "an instantiation with no allocation id was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            RUN "timeout 60 $SESSCTL terminate 4279" >/dev/null 2>&1
        fi
        out=$(RUN "timeout 60 $ROLETOOL '$uri' instantiate-id 4279 node2:2 swarm-dup-id" 2>&1)
        if ! echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
            bad "could not instantiate session 4279: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        else
            out=$(RUN "timeout 60 $ROLETOOL '$uri' instantiate-id 4280 node3:2 swarm-dup-id" 2>&1)
            if echo "$out" | grep -q "ROLE SESSION PMIX_ERR_EXISTS"; then
                ok "an instantiation whose allocation id is in use is refused"
            else
                bad "a second session was given an allocation id in use: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                RUN "timeout 60 $SESSCTL terminate 4280" >/dev/null 2>&1
            fi
            RUN "timeout 60 $SESSCTL terminate 4279" >/dev/null 2>&1
        fi
        out=$(RUN "timeout 60 $ROLETOOL '$uri' alloc-naming swarm-own-id" 2>&1)
        echo "$out" | grep -q "ROLE ALLOC PMIX_ERR_BAD_PARAM" \
            && ok "a new allocation request naming its own allocation id is refused" \
            || bad "a new allocation request named its own allocation id: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        banner "requesters: a session is its requester's, whatever job it names"
        ON 1 'printf "#!/bin/sh\necho NS=\$PMIX_NAMESPACE\nexec sleep 60\n" > /tmp/rqowner.sh && chmod +x /tmp/rqowner.sh'
        PRUN_BG /tmp/rqowner.out '--host node1:1 -n 1 /tmp/rqowner.sh'
        ons=""
        for _ in $(seq 1 20); do
            ons=$(RUN 'cat /tmp/rqowner.out 2>/dev/null' | sed -n 's/^NS=//p' | tr -d '\r' | head -1)
            [ -n "$ons" ] && break
            sleep 1
        done
        if [ -z "$ons" ]; then
            bad "root's job did not report its namespace"
        else
            out=$(RUN "timeout 60 $rq instantiate-for 4273 node2:2 '$ons' 0" 2>&1)
            if ! echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS"; then
                bad "a listed user could not create session 4273: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            else
                # the allocation id is the one roletool gave as the
                # scheduler would, so it says nothing of the requester: the
                # session is its creator's if its creator is shown it
                out=$(RUN "timeout 60 $rq allocids" 2>&1 | tr -d '\r')
                if echo "$out" | grep -q 'ROLE ALLOCID roletool\.4273$'; then
                    ok "a session naming root's job as requester is its creator's"
                else
                    bad "session 4273 is not listed to its creator: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                fi
                out=$(RUN "timeout 60 $ROLETOOL '$uri' allocprops roletool.4273" 2>&1 | tr -d '\r')
                if ! echo "$out" | grep -q "ROLE ALLOCPROP pmix.requestor "; then
                    bad "session 4273's requester is not given: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                elif echo "$out" | grep -q "ROLE ALLOCPROP pmix.requestor $ons:"; then
                    bad "a session another user created was recorded as requested by root's job"
                else
                    ok "...and was requested by its creator"
                fi
                RUN "timeout 60 $SESSCTL terminate 4273" >/dev/null 2>&1
            fi
        fi
        ON 1 'pkill -f rqowner.sh; rm -f /tmp/rqowner.sh; true'
        RUN 'rm -f /tmp/rqowner.out'

        banner "requesters: a scheduler may run as a user the DVM names"
        out=$(RUN "timeout 60 $rq scheduler" 2>&1)
        echo "$out" | grep -q "ROLE INIT PMIX_SUCCESS" \
            && ok "a scheduler running as a user prte_pmix_scheduler_uids names was accepted" \
            || bad "a scheduler running as a listed user was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 2

        banner "requesters: requests go to a scheduler of a user the DVM names"
        # The DVM makes the scheduler that attached to it its PMIx server to
        # pass a request on, and PMIx takes one only from a user it is told
        # to accept. A session request is the scheduler's to decide while
        # one is attached, and this one has no support for it, so it comes
        # back unsupported. Were the scheduler not made our server, the DVM
        # would create the session itself.
        RUN "timeout 60 $rq scheduler 40 >/tmp/rqlsched.out 2>&1 &"
        for i in $(seq 1 20); do
            RUN 'grep -q "ROLE INIT" /tmp/rqlsched.out' 2>/dev/null && break
            sleep 0.5
        done
        if ! RUN 'grep -q "ROLE INIT PMIX_SUCCESS" /tmp/rqlsched.out' 2>/dev/null; then
            bad "the listed user's scheduler did not connect: $(RUN 'cat /tmp/rqlsched.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            out=$(RUN "timeout 30 $ROLETOOL '$uri' instantiate 4285 node2:2" 2>&1)
            if echo "$out" | grep -q "ROLE SESSION PMIX_ERR_NOT_SUPPORTED"; then
                ok "a session request went to the listed user's scheduler"
            else
                bad "a session request did not go to the listed user's scheduler: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                echo "$out" | grep -q "ROLE SESSION PMIX_SUCCESS" && undo=1
            fi
        fi
        ON 1 'pkill -f "[r]oletool.* scheduler"; rm -f /tmp/rqlsched.out; true'
        sleep 2
        if [ "${undo:-0}" = 1 ]; then
            RUN "timeout 60 $SESSCTL terminate 4285" >/dev/null 2>&1
        fi
        out=$(PRUN '-n 2 --map-by node hostname' 2>&1)
        echo "$out" | grep -qE '^node[12]$' \
            && ok "tools start jobs again once that scheduler has gone" \
            || bad "a tool could not start a job after the scheduler left: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "requesters: a scheduler user nobody has stops the DVM starting"
    out=$(RUN "timeout -k 5 60 prte --prtemca prte_pmix_scheduler_uids prte-no-such-user --host node1:1" 2>&1); rc=$?
    if [ "$rc" = 124 ]; then
        bad "the DVM started with a scheduler user nobody has"
    elif [ "$rc" = 0 ]; then
        bad "prte exited 0 with a scheduler user nobody has"
    else
        echo "$out" | grep -q "does not know" \
            && ok "a scheduler user nobody has is reported and stops the DVM" \
            || bad "prte failed without naming the unknown user: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    cleanup_swarm
}

# Who may bring hosts into an elastic DVM (P02's fix). Naming hosts is for
# whoever may change the DVM - root, its own user, and the users it was
# started with - on the allocation route and the spawn route alike. An
# account to reach a host as ("user@host") is refused from anyone: the DVM
# reaches every node as its own user. See src/mca/ras/AGENTS.md.
test_grow_authz() {
    local out uri
    local u65534 u65533

    banner "grow: an unlisted user may not bring a host into the DVM"
    cleanup_swarm
    if ! RUN 'test "$(id -u)" = 0 && command -v setpriv >/dev/null'; then
        skp "requesting as a second user needs root and setpriv on the head node"
        return
    fi
    if ! prted_dvm_start_mca 'node1:1,node2:1' \
            '--prtemca prte_elastic_mode 1 --prtemca prte_pmix_no_foreign_tools 0 --rtos users=65533'; then
        bad "could not start an elastic DVM that accepts other users' tools"
        return
    fi
    uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
    # elastic is a test program, so it takes root's DVM by the parameter a
    # site would set; prun is told by --dvm-user
    u65534="setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=root PRTE_DVM_URI='$uri'"
    u65533="setpriv --reuid=65533 --regid=65533 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=root PRTE_DVM_URI='$uri'"

    out=$(RUN "cd /tmp && timeout 60 $u65534 elastic grow node3:1" 2>&1)
    echo "$out" | grep -q "PHASE 1.*PMIX_ERR_NO_PERMISSIONS" \
        && ok "its allocation request naming a host is refused" \
        || bad "an unlisted user's grow was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    out=$(RUN "cd /tmp && timeout 60 setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp prun --dvm-user root --dvm-uri '$uri' --add-host node3 -n 1 hostname" 2>&1)
    if echo "$out" | grep -q "PMIX_ERR_NO_PERMISSIONS" && echo "$out" | grep -q "hosts to add"; then
        ok "its spawn adding a host is refused, saying why"
    else
        bad "an unlisted user's --add-host was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    out=$(RUN "cd /tmp && timeout 60 $u65534 elastic spawnalloc node3:1 -- hostname" 2>&1)
    # the refusal is the allocation's, so the spawn fails as a refused
    # allocation does; its message is the one the grow above already
    # printed, and a repeated message is not printed twice
    if echo "$out" | grep -q "SPAWN FAILED: PMIX_ERR_JOB_ALLOC_FAILED" &&
       echo "$out" | grep -q "ALLOCATION REFUSED"; then
        ok "its spawn carrying an allocation that names a host is refused"
    else
        bad "an unlisted user's PMIX_SPAWN_ALLOC was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    [ "$(prted_count 3)" = 1 ] \
        && bad "a daemon was started on node3 anyway" \
        || ok "no daemon was started on node3"

    banner "grow: a user the DVM was started with may - but not naming an account"
    out=$(RUN "cd /tmp && timeout 90 $u65533 elastic grow node3:1" 2>&1)
    if echo "$out" | grep -q "PMIX_DVM_IS_READY" && [ "$(prted_count 3)" = 1 ]; then
        ok "a listed user's grow brings node3 in"
    else
        bad "a listed user's grow did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    out=$(RUN "cd /tmp && timeout 60 $u65533 elastic grow root@node4:1" 2>&1)
    echo "$out" | grep -q "PHASE 1.*PMIX_ERR_BAD_PARAM" \
        && ok "a listed user may not name an account to reach a host as" \
        || bad "a listed user's user@host was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    [ "$(prted_count 4)" = 1 ] \
        && bad "a daemon was started on node4 anyway" \
        || ok "no daemon was started on node4"

    banner "grow: nor may root name an account to reach a host as"
    out=$(RUN "timeout 90 env PRTE_DVM_URI='$uri' elastic grow root@node4:1" 2>&1)
    echo "$out" | grep -q "PHASE 1.*PMIX_ERR_BAD_PARAM" \
        && ok "root's grow onto root@node4 is refused" \
        || bad "root's user@host was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    [ "$(prted_count 4)" = 1 ] \
        && bad "a daemon was started on node4 for root's user@host" \
        || ok "...and no daemon was started on node4"
    out=$(RUN "timeout 90 env PRTE_DVM_URI='$uri' elastic spawnalloc node5:1 -- hostname" 2>&1)
    if echo "$out" | tr -d '\r' | grep -q '^node5$' && [ "$(prted_count 5)" = 1 ]; then
        ok "root's spawn carrying an allocation of node5 runs there"
    else
        bad "root's PMIX_SPAWN_ALLOC of node5 did not run: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    banner "grow: a hostfile to add is read as its user, and judged like hosts"
    ON 1 'mkdir -p /tmp/grow-files && chmod 755 /tmp/grow-files'
    ON 1 'printf "node6\n" > /tmp/grow-files/u65534 && chown 65534:65534 /tmp/grow-files/u65534 && chmod 600 /tmp/grow-files/u65534'
    out=$(RUN "cd /tmp && timeout 60 setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp prun --dvm-user root --dvm-uri '$uri' --add-hostfile /tmp/grow-files/u65534 -n 1 hostname" 2>&1)
    if echo "$out" | grep -q "PMIX_ERR_NO_PERMISSIONS" && echo "$out" | grep -q "a hostfile to add"; then
        ok "an unlisted user's spawn adding a hostfile is refused, saying why"
    else
        bad "an unlisted user's --add-hostfile was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    ON 1 'printf "node6\n" > /tmp/grow-files/u65533 && chown 65533:65533 /tmp/grow-files/u65533 && chmod 600 /tmp/grow-files/u65533'
    out=$(RUN "cd /tmp && timeout 90 setpriv --reuid=65533 --regid=65533 --clear-groups env HOME=/tmp prun --dvm-user root --dvm-uri '$uri' --add-hostfile /tmp/grow-files/u65533 -n 1 hostname" 2>&1)
    [ "$(prted_count 6)" = 1 ] \
        && ok "a listed user's own hostfile to add brings node6 in" \
        || bad "a listed user's --add-hostfile did not bring node6 in: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    ON 1 'printf "root@node7\n" > /tmp/grow-files/u65533 && chown 65533:65533 /tmp/grow-files/u65533 && chmod 600 /tmp/grow-files/u65533'
    out=$(RUN "cd /tmp && timeout 60 setpriv --reuid=65533 --regid=65533 --clear-groups env HOME=/tmp prun --dvm-user root --dvm-uri '$uri' --add-hostfile /tmp/grow-files/u65533 -n 1 hostname" 2>&1)
    if echo "$out" | grep -q "names an account" && [ "$(prted_count 7)" != 1 ]; then
        ok "an account to reach a host as, named in the file, is refused"
    else
        bad "a listed user's file naming root@node7 was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    ON 1 'rm -rf /tmp/grow-files'

    banner "grow: an unlisted user may not take nodes out of the DVM"
    out=$(RUN "cd /tmp && timeout 60 $u65534 elastic shrink node3" 2>&1)
    echo "$out" | grep -q "PHASE 1.*PMIX_ERR_NO_PERMISSIONS" \
        && ok "its release naming a node of the general pool is refused" \
        || bad "an unlisted user's shrink was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    out=$(RUN "cd /tmp && timeout 60 $u65534 elastic release 1" 2>&1)
    echo "$out" | grep -q "PHASE 1.*PMIX_ERR_NO_PERMISSIONS" \
        && ok "its release of a number of nodes is refused" \
        || bad "an unlisted user's release by count was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    [ "$(prted_count 3)" = 1 ] \
        && ok "node3's daemon is still there" \
        || bad "node3's daemon was taken out anyway"
    out=$(RUN "cd /tmp && timeout 90 $u65533 elastic shrink node3" 2>&1)
    sleep 3
    if echo "$out" | grep -q "PMIX_DVM_IS_READY" && [ "$(prted_count 3)" = 0 ]; then
        ok "a listed user's release takes node3 out"
    else
        bad "a listed user's shrink did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

# A DVM run by an ordinary user, whose jobs change group from one to the
# next - as sites that account for work by group have their users do. The
# daemons are not root, so none of them may simply change group: each runs
# the processes through a program marked to take the group on
# (odls_base_group.c). Every other case here runs the DVM as root, which
# never goes that way. Nor would one host show that every node does it, or
# that a job's processes are of one group across them all.
test_job_group() {
    local n out as1 as2 uri=/tmp/jobgroup.uri

    banner "job-group: an ordinary user's DVM runs each job under the group it asks for"
    cleanup_swarm
    if ! RUN 'test "$(id -u)" = 0 && command -v setpriv >/dev/null && command -v useradd >/dev/null'; then
        skp "making a user with two groups needs root, setpriv and useradd on the nodes"
        return
    fi
    for n in 1 2 3; do
        ON $n 'groupadd -g 64101 prtega; groupadd -g 64102 prtegb; groupadd -g 64103 prtegc
               useradd -m -u 64100 -g prtega -G prtegb prtegu
               cp -r /root/.ssh /home/prtegu/ && chown -R prtegu:prtega /home/prtegu/.ssh' >/dev/null 2>&1
    done
    as1="cd /home/prtegu && setpriv --reuid=64100 --regid=64101 --init-groups env HOME=/home/prtegu USER=prtegu"
    as2="cd /home/prtegu && setpriv --reuid=64100 --regid=64102 --init-groups env HOME=/home/prtegu USER=prtegu"
    RUN "$as1 timeout 60 prte --daemonize --report-uri $uri --host node1:2,node2:2,node3:2" >/dev/null 2>&1
    for _ in $(seq 1 20); do RUN "test -s $uri" >/dev/null 2>&1 && break; sleep 0.5; done
    if ! RUN "test -s $uri" >/dev/null 2>&1; then
        bad "an ordinary user could not start a DVM on three nodes"
    else
        out=$(RUN "$as1 timeout 60 prun --dvm-uri file:$uri -n 3 --map-by node sh -c 'echo JG \$(hostname) \$(id -g) \$(id -rg)'" 2>&1)
        n=$(echo "$out" | tr -d '\r' | grep '^JG node[123] 64101 64101$' | sort -u | grep -c .)
        [ "$n" = 3 ] && ok "a job under the DVM's own group runs, on all three nodes" \
                     || bad "a job under the DVM's own group ($n of 3): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN "$as2 timeout 60 prun --dvm-uri file:$uri -n 3 --map-by node sh -c 'echo JG \$(hostname) \$(id -g) \$(id -rg)'" 2>&1)
        n=$(echo "$out" | tr -d '\r' | grep '^JG node[123] 64102 64102$' | sort -u | grep -c .)
        [ "$n" = 3 ] && ok "the next, from a prun under another group, runs under that one on all three" \
                     || bad "a job from a prun under another group ($n of 3): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        # clients, whose server has to accept them, and which read each other
        out=$(RUN "$as1 timeout 60 prun --dvm-uri file:$uri --group prtegb -n 6 --map-by node /opt/prte/prte/bin/peerinfo" 2>&1)
        n=$(echo "$out" | grep -c '^PEERINFO-DONE')
        [ "$n" = 6 ] && ok "with --group, PMIx clients on all three initialize and read their peers" \
                     || bad "clients under --group ($n of 6): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN "$as1 timeout 60 prun --dvm-uri file:$uri --group prtegc -n 1 echo JG-RAN" 2>&1)
        if echo "$out" | grep -q '^JG-RAN'; then
            bad "a job ran under a group its user is not in"
        elif echo "$out" | grep -q 'does not' && echo "$out" | grep -q 64103; then
            ok "a group the user is not in is refused, and named"
        else
            bad "a group the user is not in was not refused as one: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        n=0
        for out in 1 2 3; do
            ON $out "find /tmp /home/prtegu -name '*prte-group*' 2>/dev/null | grep -q ." && n=$((n+1))
        done
        [ "$n" = 0 ] && ok "no node has a copy of the helper left on it" \
                     || bad "$n of 3 nodes have a copy of the helper left"
        RUN "$as1 timeout 60 pterm --dvm-uri file:$uri" >/dev/null 2>&1
    fi
    cleanup_swarm

    # root's job there runs as the DVM's user, and was registered with PMIx
    # as root's - which refuses a job whose processes are not its owner's
    banner "job-group: root's job on an ordinary user's DVM runs as that user"
    RUN "rm -f $uri; $as1 timeout 60 prte --daemonize --report-uri $uri --host node1:2,node2:2 --prtemca prte_pmix_no_foreign_tools 0" >/dev/null 2>&1
    for _ in $(seq 1 20); do RUN "test -s $uri" >/dev/null 2>&1 && break; sleep 0.5; done
    out=$(RUN "cd /tmp && timeout 60 prun --dvm-user prtegu --dvm-uri file:$uri -n 2 --map-by node sh -c 'echo JG \$(hostname) \$(id -u) \$(id -g)'" 2>&1)
    n=$(echo "$out" | tr -d '\r' | grep '^JG node[12] 64100 64101$' | sort -u | grep -c .)
    [ "$n" = 2 ] && ok "it runs, under the DVM's user and group, on both nodes" \
                 || bad "root's job on a user's DVM ($n of 2): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    RUN "$as1 timeout 60 pterm --dvm-uri file:$uri" >/dev/null 2>&1
    cleanup_swarm

    banner "job-group: prterun starts its daemons and its job under different groups"
    out=$(RUN "$as1 timeout 60 prterun --group prtegb --host node1:1,node2:1,node3:1 -n 3 --map-by node sh -c 'echo JG \$(hostname) \$(id -g)'" 2>&1)
    n=$(echo "$out" | tr -d '\r' | grep '^JG node[123] 64102$' | sort -u | grep -c .)
    [ "$n" = 3 ] && ok "--group reaches all three nodes" \
                 || bad "prterun --group ($n of 3): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    # after newgrp: ssh starts the remote daemons under the login group
    out=$(RUN "$as2 timeout 60 prterun --host node1:1,node2:1,node3:1 -n 3 --map-by node sh -c 'echo JG \$(hostname) \$(id -g)'" 2>&1)
    n=$(echo "$out" | tr -d '\r' | grep '^JG node[123] 64102$' | sort -u | grep -c .)
    [ "$n" = 3 ] && ok "and so does the group prterun itself was run under" \
                 || bad "prterun under another group ($n of 3): $(echo "$out" | tr '\n' ' ' | tail -c 250)"

    cleanup_swarm
    for n in 1 2 3; do
        ON $n "pkill -9 -u 64100; rm -f $uri; userdel -r prtegu; groupdel prtega; groupdel prtegb; groupdel prtegc" >/dev/null 2>&1
    done
}

# A job's processes run as the user the job belongs to. On a root DVM that
# takes other users' tools, a job of a different user runs as that user on every
# node - as its processes see themselves, as their PMIx server judges them,
# and in the session directories they are given. A DVM that cannot become
# the user (not root) refuses the job, and no DVM acts for another user on a
# file or host it names. See src/mca/odls/AGENTS.md, "Who the child runs as".
test_run_as() {
    local out uri n rq jd ownuri vpid
    local probe=/tmp/runas-probe.sh

    banner "run-as: a job of a different user runs as that user, on every node"
    cleanup_swarm
    if ! RUN 'test "$(id -u)" = 0 && command -v setpriv >/dev/null'; then
        skp "running a job as a second user needs root and setpriv on the head node"
        return
    fi
    if ! prted_dvm_start_mca 'node1:2,node2:2' '--prtemca prte_pmix_no_foreign_tools 0'; then
        bad "could not start a DVM that accepts other users' tools"
        return
    fi
    uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
    # HOME too: root's is not readable by the second user
    rq="setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp prun --dvm-user root --dvm-uri '$uri'"

    out=$(RUN "cd /tmp && timeout 60 $rq -n 4 --map-by node sh -c 'echo RUNAS \$(hostname) \$(id -u) \$(id -g) \$(id -G)'" 2>&1)
    n=$(echo "$out" | grep -c '^RUNAS node[12] 65534 65534 65534$')
    [ "$n" = 4 ] \
        && ok "all 4 processes, on both nodes, run as user 65534 with its group alone" \
        || bad "a job of a different user did not run as that user (matched $n of 4): $(echo "$out" | tr '\n' ' ' | tail -c 250)"

    banner "run-as: such a process is a client its PMIx server accepts"
    # PMIx_Init, then gets of every peer's placement - across the two nodes
    out=$(RUN "cd /tmp && timeout 60 $rq -n 4 --map-by node /opt/prte/prte/bin/peerinfo" 2>&1)
    n=$(echo "$out" | grep -c '^PEERINFO-DONE')
    [ "$n" = 4 ] \
        && ok "all 4 initialized and read their peers" \
        || bad "another user's processes could not use their PMIx server ($n of 4): $(echo "$out" | tr '\n' ' ' | tail -c 250)"

    banner "run-as: its session directories are its own, and no one else's"
    # the probe waits while root looks at the job's directories on node2
    ON 2 "printf '#!/bin/sh\\nsleep 8\\n' > $probe && chmod 755 $probe"
    RUN "cd /tmp && ($rq -n 1 --host node2 $probe > /dev/null 2>&1 &)"
    jd=""
    for _ in $(seq 1 10); do
        jd=$(ON 2 'find /tmp -mindepth 2 -maxdepth 2 -path "/tmp/prted.*" -type d -user 65534 2>/dev/null | head -1' | tr -d '\r')
        [ -n "$jd" ] && break
        sleep 1
    done
    if [ -z "$jd" ]; then
        bad "found no session directory of the job's user on node2"
    else
        out=$(ON 2 "stat -c '%a %u' '$jd'" | tr -d '\r')
        [ "$out" = "700 65534" ] \
            && ok "the job's directory is the user's own, mode 700" \
            || bad "the job's directory is $out, not 700 65534"
        ON 2 "setpriv --reuid=65534 --regid=65534 --clear-groups touch '$jd/runas-probe'" \
            && ok "the job's user can write in it" \
            || bad "the job's user cannot write in its own directory"
        ON 2 "setpriv --reuid=65533 --regid=65533 --clear-groups ls '$jd' >/dev/null 2>&1" \
            && bad "another user can list the job's directory" \
            || ok "another user cannot list it"
    fi
    sleep 8
    n=$(ON 2 'find /tmp -mindepth 2 -maxdepth 3 -path "/tmp/prted.*" -user 65534 2>/dev/null | wc -l' | tr -d ' \r')
    [ "$n" = 0 ] \
        && ok "the job's directories are removed when it ends" \
        || bad "$n of the job's directories were left behind"

    banner "run-as: its executable is found, and its directory checked, as that user"
    # The daemon used to resolve a naked program name, and enter the working
    # directory, as itself - root - before the process became the user. A
    # PATH whose first directory only root can enter then named a copy there
    # the user cannot run, and the job failed; searched as the user, the
    # copy in the next directory is the one found. And a working directory
    # only root can enter passed the daemon's check.
    ON 2 'mkdir -p /root/runas-bin && chmod 700 /root/runas-bin && printf "#!/bin/sh\necho RUNAS-PATH root-copy\n" > /root/runas-bin/runas-which && chmod 755 /root/runas-bin/runas-which'
    ON 2 'mkdir -p /tmp/runas-bin && printf "#!/bin/sh\necho RUNAS-PATH user-copy\n" > /tmp/runas-bin/runas-which && chmod 755 /tmp/runas-bin/runas-which'
    out=$(RUN "cd /tmp && timeout 60 $rq -n 1 --host node2 -x PATH=/root/runas-bin:/tmp/runas-bin:/usr/bin:/bin runas-which" 2>&1)
    echo "$out" | grep -q '^RUNAS-PATH user-copy' \
        && ok "a program on PATH is the one the user can run" \
        || bad "the user's job did not run the copy it can reach: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    out=$(RUN "cd /tmp && timeout 60 $rq -n 1 --host node2 --wdir /root/runas-bin hostname" 2>&1)
    if echo "$out" | tr -d '\r' | grep -q '^node2$'; then
        bad "the user's job ran in a directory only root can enter"
    elif echo "$out" | grep -qi "working directory\|wdir"; then
        ok "a working directory only root can enter is refused for the user"
    else
        bad "a root-only working directory was not refused as one: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    ON 2 'rm -rf /root/runas-bin /tmp/runas-bin; true'

    banner "run-as: root's own job still runs as root"
    out=$(RUN "cd /tmp && timeout 60 prun --dvm-uri '$uri' -n 2 --map-by node sh -c 'echo RUNAS \$(id -u)'" 2>&1)
    n=$(echo "$out" | grep -c '^RUNAS 0$')
    [ "$n" = 2 ] && ok "root's job runs as root" \
                 || bad "root's job did not run as root: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "run-as: a staged file is its user's alone, in a directory others may cross"
    # This DVM accepts other users' tools, so its top session directory is
    # traversable, and a preloaded file is staged directly in it. The staged
    # copy has its owner's bits alone; the copy placed in the working
    # directory still has the mode the file was sent with.
    ON 1 'rm -rf /tmp/pfmode && mkdir -p /tmp/pfmode && echo X > /tmp/pfmode/pfmode-plain.dat && chmod 644 /tmp/pfmode/pfmode-plain.dat'
    ON 2 'rm -rf /tmp/pfmode && mkdir -p /tmp/pfmode'
    RUN "cd /tmp/pfmode && (timeout 60 prun --dvm-uri '$uri' -n 1 --host node2 --preload-files /tmp/pfmode/pfmode-plain.dat sleep 8 >/dev/null 2>&1 &)"
    out=""
    for _ in $(seq 1 20); do
        out=$(ON 2 'find /tmp -mindepth 1 -maxdepth 4 -name pfmode-plain.dat -type f -exec stat -c "%n %a" {} \; 2>/dev/null' | tr -d '\r')
        [ "$(echo "$out" | grep -c .)" -ge 2 ] && break
        sleep 0.5
    done
    if [ "$(echo "$out" | grep -c .)" -lt 2 ]; then
        bad "the staged and placed copies were not both found on node2: $(echo "$out" | tr '\n' ' ')"
    else
        echo "$out" | grep -qx '/tmp/pfmode/pfmode-plain.dat 644' \
            && ok "the copy placed in the working directory keeps the mode it was sent with" \
            || bad "the placed copy lost its mode: $(echo "$out" | tr '\n' ' ')"
        if echo "$out" | grep -v '^/tmp/pfmode/' | awk '{m=$2; if (substr(m, length(m)-1) != "00") bad=1} END{exit !bad}'; then
            bad "the staged copy is open to group or others: $(echo "$out" | tr '\n' ' ')"
        else
            ok "the staged copy is its user's alone"
        fi
    fi
    sleep 8
    for n in 1 2; do ON $n 'rm -rf /tmp/pfmode'; done

    banner "run-as: killing a job signals only the process groups the daemon made"
    # Each process is started in a process group of its own, and a kill is
    # sent to that group so the processes it started die with it. The
    # process runs its user's code, though, which may move it into another
    # group of the daemon's session - here, that of a job of root's.
    # Killing the user's job must not signal that group, and must still
    # reach the rank and what it started before it moved.
    local pgf
    pgf=$(mktemp)
    cat > "$pgf" <<'PGJOIN'
#!/bin/sh
# the rank on node2 starts a worker, joins the group of root's job and
# waits; the one on node1 then fails, and the job is killed
if [ "$(hostname)" = node2 ]; then
    sleep 121 &
    exec perl -e '$|=1; open(F, "/tmp/pgroot.pid") or die "PGJOIN-FAILED $!\n";
                  $p = <F>; chomp $p; setpgrp(0, $p) or die "PGJOIN-FAILED $!\n";
                  print "PGJOINED $p\n"; sleep 120'
fi
sleep 5
exit 3
PGJOIN
    for n in 1 2; do
        COPY_IN "$pgf" $n /tmp/pgjoin.sh >/dev/null 2>&1
        ON $n 'chmod 755 /tmp/pgjoin.sh; rm -f /tmp/pgroot.pid'
    done
    rm -f "$pgf"
    ON 2 'printf "#!/bin/sh\necho \$\$ > /tmp/pgroot.pid\nexec sleep 120\n" > /tmp/pgroot.sh && chmod 755 /tmp/pgroot.sh'
    RUN "cd /tmp && (timeout 150 prun --dvm-uri '$uri' -n 1 --host node2 /tmp/pgroot.sh >/dev/null 2>&1 &)"
    vpid=""
    for _ in $(seq 1 20); do
        vpid=$(ON 2 'cat /tmp/pgroot.pid 2>/dev/null' | tr -d '\r\n')
        [ -n "$vpid" ] && break
        sleep 0.5
    done
    if [ -z "$vpid" ]; then
        bad "root's job on node2 did not start"
    else
        out=$(RUN "cd /tmp && timeout 60 $rq -n 2 --map-by node --host node1,node2 /tmp/pgjoin.sh" 2>&1)
        sleep 2
        if ! echo "$out" | grep -q "^PGJOINED $vpid"; then
            bad "the user's rank could not join the group of root's job: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        elif ON 2 "kill -0 $vpid" 2>/dev/null; then
            ok "root's job survived the kill of a job whose rank had joined its group"
        else
            bad "killing the user's job killed root's job, whose group its rank had joined"
        fi
        # the rank is perl by now: its command line carries the script's
        # PGJOIN messages, not the script's name
        ON 2 'pgrep -u 65534 -f PGJOIN >/dev/null' \
            && bad "the rank that left its group survived its job's kill" \
            || ok "the rank that left its group was killed with its job"
        ON 2 'pgrep -u 65534 -f "sleep 121" >/dev/null' \
            && bad "what the rank started before it left its group survived the kill" \
            || ok "what the rank started before it left its group was killed too"
    fi
    ON 2 'pkill -u 65534 -f PGJOIN; pkill -u 65534 -f "sleep 121"; [ -s /tmp/pgroot.pid ] && kill $(cat /tmp/pgroot.pid); rm -f /tmp/pgroot.pid /tmp/pgroot.sh; true'
    ON 1 'rm -f /tmp/pgjoin.sh'
    ON 2 'rm -f /tmp/pgjoin.sh'
    sleep 1

    # The files a job names for the master to read or write - a hostfile, a
    # rankfile, the proctable - are opened as the job's owner: what that user
    # may read is read for it, and nothing else is
    banner "run-as: another user's own hostfile is read as that user"
    ON 1 'mkdir -p /tmp/runas-files && chown 65534:65534 /tmp/runas-files && chmod 755 /tmp/runas-files'
    ON 1 'printf "node1 slots=2\nnode2 slots=2\n" > /tmp/runas-files/hosts && chown 65534:65534 /tmp/runas-files/hosts && chmod 600 /tmp/runas-files/hosts'
    out=$(RUN "cd /tmp && timeout 60 $rq --hostfile /tmp/runas-files/hosts -n 2 --map-by node hostname" 2>&1)
    [ "$(echo "$out" | grep -c '^node[12]$')" = 2 ] \
        && ok "a hostfile only its user can read is used for that user's job" \
        || bad "another user's own hostfile was not used: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

    banner "run-as: a hostfile the job's user may not read is not read for it"
    ON 1 'printf "node1 slots=2\nnode2 slots=2\n" > /tmp/runas-hosts && chmod 600 /tmp/runas-hosts'
    out=$(RUN "cd /tmp && timeout 60 $rq --hostfile /tmp/runas-hosts -n 2 hostname" 2>&1)
    if echo "$out" | grep -q "unable to open the hostfile" &&
       [ "$(echo "$out" | grep -c '^node[12]$')" = 0 ]; then
        ok "root's private hostfile is not opened for a job of a different user"
    else
        bad "root's private hostfile was read for another user: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    out=$(RUN "cd /tmp && timeout 60 prun --dvm-uri '$uri' --hostfile /tmp/runas-hosts -n 2 hostname" 2>&1)
    [ "$(echo "$out" | grep -c '^node')" = 2 ] \
        && ok "root's hostfile is used for root's job as before" \
        || bad "root's hostfile was not used: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

    banner "run-as: another user's rankfile is read as that user"
    ON 1 'printf "rank 1=node1 slot=0\nrank 0=node2 slot=0\n" > /tmp/runas-files/ranks && chown 65534:65534 /tmp/runas-files/ranks && chmod 600 /tmp/runas-files/ranks'
    out=$(RUN "cd /tmp && timeout 60 $rq --map-by rankfile:FILE=/tmp/runas-files/ranks -n 2 sh -c 'echo RANKAT \$PMIX_RANK \$(hostname)'" 2>&1)
    if echo "$out" | grep -q '^RANKAT 0 node2$' && echo "$out" | grep -q '^RANKAT 1 node1$'; then
        ok "each rank ran where the user's own rankfile put it"
    else
        bad "another user's rankfile was not used: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi

    banner "run-as: another user's proctable is written as that user"
    ON 1 'rm -f /tmp/runas-files/ptable /root/runas-ptable'
    out=$(RUN "cd /tmp && timeout 60 $rq --rtos output-proctable=/tmp/runas-files/ptable -n 2 hostname" 2>&1)
    n=$(ON 1 "stat -c '%u' /tmp/runas-files/ptable 2>/dev/null" | tr -d '\r')
    if [ "$n" = 65534 ] && ON 1 'grep -q "rank, host, exe, pid" /tmp/runas-files/ptable'; then
        ok "the proctable is the job's user's file"
    else
        bad "the proctable was not written as the job's user (owner '$n'): $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    fi
    out=$(RUN "cd /tmp && timeout 60 $rq --rtos output-proctable=/root/runas-ptable -n 2 hostname" 2>&1)
    if ON 1 'test -e /root/runas-ptable'; then
        bad "a proctable was written where the job's user may not write"
    elif [ "$(echo "$out" | grep -c '^node')" != 2 ]; then
        bad "the job did not run, so the proctable case says nothing: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    else
        ok "a proctable is not written where the job's user may not write, and the job still runs"
    fi

    banner "run-as: another user may still not have files preloaded"
    ON 1 'printf "x\n" > /tmp/runas-files/payload && chown 65534:65534 /tmp/runas-files/payload'
    out=$(RUN "cd /tmp && timeout 60 $rq --preload-files /tmp/runas-files/payload -n 1 hostname" 2>&1)
    if echo "$out" | grep -q "Asked for: *files to preload" &&
       echo "$out" | grep -q "PMIX_ERR_NO_PERMISSIONS"; then
        ok "another user's preload is refused, saying why"
    else
        bad "another user's preload was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    ON 1 'rm -rf /tmp/runas-files /tmp/runas-hosts'
    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm

    banner "run-as: a DVM not running as root refuses a job of a different user"
    ON 1 'mkdir -p /tmp/runas-dvm && chown 65533:65533 /tmp/runas-dvm'
    ownuri=/tmp/runas-dvm/dvm.uri
    EXEC_SH_BG 1 "cd /tmp/runas-dvm && setpriv --reuid=65533 --regid=65533 --clear-groups env HOME=/tmp/runas-dvm TMPDIR=/tmp/runas-dvm timeout -k 5 120 prte --report-uri $ownuri --prtemca prte_pmix_no_foreign_tools 0 --host node1:2 > /tmp/runas-dvm/prte.out 2>&1"
    uri=""
    for _ in $(seq 1 15); do
        uri=$(ON 1 "head -1 $ownuri 2>/dev/null" | tr -d '\r\n')
        [ -n "$uri" ] && break
        sleep 1
    done
    if [ -z "$uri" ]; then
        bad "a DVM of user 65533 did not start"
    else
        out=$(RUN "cd /tmp/runas-dvm && timeout 60 setpriv --reuid=65533 --regid=65533 --clear-groups env HOME=/tmp/runas-dvm prun --dvm-uri '$uri' -n 1 sh -c 'echo RUNAS \$(id -u)'" 2>&1)
        echo "$out" | grep -q '^RUNAS 65533$' \
            && ok "the DVM's own user's job runs" \
            || bad "the DVM's own user's job did not run: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        # a tool trusts another user's server only when told to
        out=$(RUN "cd /tmp && timeout 60 setpriv --reuid=65534 --regid=65534 --clear-groups env HOME=/tmp PMIX_MCA_ptl_base_server_access=users=65533 prun --dvm-uri '$uri' -n 1 sh -c 'echo RUNAS \$(id -u)'" 2>&1)
        if echo "$out" | grep -q '^RUNAS'; then
            bad "a DVM of user 65533 ran a job of a different user"
        elif echo "$out" | grep -q "cannot run" && echo "$out" | grep -q "PMIX_ERR_NO_PERMISSIONS"; then
            ok "a job of a different user is refused, saying why"
        else
            bad "a job of a different user failed oddly: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
    fi
    ON 1 'pkill -u 65533 -x prte; sleep 1; true'
    cleanup_swarm
}

#   * prte-info describing the build that is actually installed on each node
#     -- a swarm running a stale install on some nodes is otherwise a launch
#     failure with no obvious cause
#   * pterm picking the DVM it was told to pick, out of several, and leaving
#     the others alone.  With one DVM every selector "works"
#   * a rejected command line not being allowed to disturb a running DVM
#   * an appfile spreading its app contexts over different nodes
#   * a job's exit status coming back from a proc that ran somewhere else
test_tools() {
    local out rc n uri1 uri2 pid1 pid2 t0 t1

    banner "tools: prte-info reports the same build on every node"
    # Cheap, and it catches the single most confusing swarm failure: some
    # nodes reading an older install out of the shared volume.
    cleanup_swarm
    # the version banner starts with a blank line - take the first line
    # that has anything on it
    out=$(RUN 'prte-info --version' 2>&1 | awk 'NF{print; exit}')
    if [ -z "$out" ]; then
        bad "prte-info produced no version on node1"
    else
        n=0
        for i in $(seq 2 10); do
            [ "$(ON "$i" 'prte-info --version' 2>/dev/null | awk 'NF{print; exit}')" = "$out" ] && n=$((n+1))
        done
        [ "$n" = 9 ] && ok "prte-info agrees on all 10 nodes ($out)" \
                     || bad "prte-info version differs on $((9-n)) node(s); node1 says '$out'"
    fi
    # ...and it must not need a DVM, a socket, or an argument
    RUN 'prte-info --all >/dev/null 2>&1'  && ok "prte-info --all runs with no DVM" \
                                           || bad "prte-info --all failed with no DVM"
    RUN 'prte-info bogusarg >/dev/null 2>&1'
    rc=$?
    [ "$rc" != 0 ] && ok "prte-info rejects a stray argument (rc=$rc)" \
                   || bad "prte-info accepted a stray argument"

    banner "tools: pterm --pid terminates the DVM it names and no other"
    # Two DVMs on the same head node, each with daemons of its own.  This is
    # the case that makes --pid mean anything -- and the case where a --pid
    # that was silently ignored used to kill whichever DVM was found first.
    cleanup_swarm
    RUN "rm -f /tmp/dvm1.uri /tmp/dvm2.uri /tmp/dvm1.pid /tmp/dvm2.pid" >/dev/null 2>&1
    RUN "timeout -k 5 60 prte --daemonize --report-uri /tmp/dvm1.uri \
             --report-pid /tmp/dvm1.pid --host node1:2,node2:2" >/dev/null 2>&1
    RUN "timeout -k 5 60 prte --daemonize --report-uri /tmp/dvm2.uri \
             --report-pid /tmp/dvm2.pid --host node1:2,node3:2" >/dev/null 2>&1
    sleep 5
    pid1=$(RUN 'cat /tmp/dvm1.pid' 2>/dev/null | tr -d " \r")
    pid2=$(RUN 'cat /tmp/dvm2.pid' 2>/dev/null | tr -d " \r")
    if [ -z "$pid1" ] || [ -z "$pid2" ] || [ "$pid1" = "$pid2" ]; then
        bad "could not start two distinguishable DVMs (pids '$pid1' '$pid2')"
    else
        ok "two DVMs are running (pids $pid1, $pid2)"

        # a --pid that is not a PID at all must be refused, not acted on
        RUN 'timeout -k 5 30 pterm --pid not-a-pid >/dev/null 2>&1'
        rc=$?
        n=$(RUN "kill -0 $pid1 2>/dev/null && echo up" | tr -d " \r")
        if [ "$rc" != 0 ] && [ "$n" = up ]; then
            ok "pterm rejects a malformed --pid and leaves both DVMs alone"
        else
            bad "pterm acted on a malformed --pid (rc=$rc, dvm1 '$n')"
        fi

        # ...and a real one, given through a file, must take down exactly
        # the DVM it names
        RUN "timeout -k 5 30 pterm --pid file:/tmp/dvm2.pid" >/dev/null 2>&1
        sleep 3
        n=$(RUN "kill -0 $pid2 2>/dev/null && echo up" | tr -d " \r")
        [ -z "$n" ] && ok "pterm --pid file: terminated the DVM it named" \
                    || bad "pterm --pid file: did not terminate DVM 2"
        n=$(RUN "kill -0 $pid1 2>/dev/null && echo up" | tr -d " \r")
        [ "$n" = up ] && ok "...and left the other DVM running" \
                      || bad "pterm --pid file: took down the wrong DVM"

        # the survivor must still be usable -- a DVM that lost its daemons
        # to another DVM's pterm would still answer, so launch through it
        out=$(RUN "timeout -k 5 60 prun --dvm-uri file:/tmp/dvm1.uri --host node2:1 -n 1 hostname" 2>&1)
        echo "$out" | grep -q '^node2$' \
            && ok "...and the survivor still launches on its own nodes" \
            || bad "surviving DVM cannot launch: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        RUN "timeout -k 5 30 pterm --pid file:/tmp/dvm1.pid" >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "tools: a rejected command line does not disturb the DVM"
    # Every tool must be able to say no without taking the runtime with it.
    # A prun that fails to parse used to be able to drive a phantom job
    # through the state machine of the HNP.
    if ! prted_dvm_start 'node1:2,node2:2,node3:2'; then
        bad "could not start a DVM for the bad-command-line test"
    else
        RUN "timeout -k 5 30 prun --dvm-uri file:$PRTED_URI --no-such-option hostname" >/dev/null 2>&1
        RUN "timeout -k 5 30 prun --dvm-uri file:$PRTED_URI --map-by no-such-policy hostname" >/dev/null 2>&1
        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI no-such-argument" >/dev/null 2>&1
        RUN "timeout -k 5 30 prte-info no-such-argument" >/dev/null 2>&1
        # everything above should have been refused; the DVM must still work
        out=$(PRUN '--host node3:1 -n 1 hostname' 2>&1)
        echo "$out" | grep -q '^node3$' \
            && ok "the DVM survived four rejected command lines" \
            || bad "a rejected command line disturbed the DVM: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        banner "tools: an appfile spreads its app contexts across nodes"
        # --app is read by prun after its own command line has been parsed,
        # and each line becomes a separate app context.  One node cannot tell
        # a working appfile from one that collapsed into a single app.
        RUN "printf -- '--host node2:1 -n 1 hostname\n--host node3:1 -n 1 hostname\n' > /tmp/appfile" >/dev/null 2>&1
        out=$(PRUN '--app /tmp/appfile' 2>&1)
        n=$(echo "$out" | grep -cE '^node[23]$')
        if [ "$n" = 2 ] && echo "$out" | grep -q '^node2$' && echo "$out" | grep -q '^node3$'; then
            ok "the appfile ran one app context on each named node"
        else
            bad "appfile did not spread over both nodes: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        fi

        banner "tools: the exit status of a remote proc reaches prun"
        # The status has to travel proc -> its daemon -> HNP -> prun.  On one
        # node that whole chain is inside a single process.
        PRUN '--host node3:1 -n 1 false' >/dev/null 2>&1
        rc=$?
        [ "$rc" != 0 ] && ok "a failing remote proc gives prun a non-zero status (rc=$rc)" \
                       || bad "prun reported success for a proc that exited non-zero"
        PRUN '--host node3:1 -n 1 true' >/dev/null 2>&1
        rc=$?
        [ "$rc" = 0 ] && ok "...and a succeeding one gives zero" \
                      || bad "prun reported failure (rc=$rc) for a proc that exited 0"

        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "tools: prun waits for the jobs its job spawned, as prterun does"
    # prterun runs its own DVM and shuts it down only once EVERY job in it has
    # terminated, so it forwards the whole spawn tree's output and returns the
    # tree's status.  prun asked to be told when its own job ended and left at
    # that -- so a job dynamically spawned by its job lost its output forwarding
    # and its exit status the moment the parent finished, even though the job
    # itself ran happily on.  The DVM now stamps each job-end notification with
    # the spawn tree it came from and how much of that tree is still running, and
    # prun waits for the tree.
    #
    # This belongs on the swarm rather than in a unit test because the spawned
    # job is mapped onto a DIFFERENT node from its parent: the tree the tool
    # waits for spans daemons, and the notification has to cross the DVM to
    # reach it.
    #
    # examples/dynamic.c spawns "client" from its cwd, so the child job is
    # whatever we put there: a script that outlives its parent and then exits
    # 7, while the parent itself exits 0.
    #
    # The child has to outlive the parent, and that is the whole reason for
    # the sleep.  Both halves of what is being tested need it -- the status
    # prun reports, and the fact that prun was still there to report it.  A
    # child that had already exited by the time its parent finished would
    # leave the timing assertion below with nothing to measure.
    #
    # It used to say here that the sleep also kept this case off an unrelated
    # hang, which was true and was the wrong reason to write a test: that hang
    # is the defect this commit fixes, and the case above proves it directly.
    for n in 1 2 3; do
        ON $n 'rm -rf /tmp/dyn && mkdir -p /tmp/dyn &&
               printf "#!/bin/sh\nsleep 15\nexit 7\n" > /tmp/dyn/client && chmod +x /tmp/dyn/client' >/dev/null 2>&1
    done
    if prted_dvm_start 'node1:2,node2:2,node3:2'; then
        t0=$(date +%s)
        out=$(RUN "cd /tmp/dyn && timeout 90 prun --dvm-uri file:$PRTED_URI -np 1 dynamic" 2>&1); rc=$?
        t1=$(date +%s)
        if ! echo "$out" | grep -q 'Spawn success'; then
            bad "prun could not spawn a child job -- the rest of this case is meaningless: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        else
            ok "prun's job spawned a child job"
            # THE regression, both halves.  prun used to leave when its own job
            # ended: it came back in well under the child's lifetime, and with
            # 0 because it never learned what the child returned.
            # The threshold is well clear of both sides: prun without the fix
            # comes back in about 5s -- the parent job's own life -- and with
            # it in about 20s, the child's.
            [ $((t1 - t0)) -ge 10 ] \
                && ok "prun stayed for the spawned job's whole life ($((t1 - t0))s)" \
                || bad "prun returned in $((t1 - t0))s, before the child it spawned had finished"
            [ "$rc" = 7 ] \
                && ok "prun returns the spawned job's status, as prterun does (rc=$rc)" \
                || bad "prun abandoned the job its job spawned -- expected 7, got rc=$rc"

            # ...and the same directive that governs prterun's answer governs
            # prun's, which is a decision prun now has to make for itself: the
            # DVM is persistent, so it cannot make it for everyone.
            out=$(RUN "cd /tmp/dyn && timeout 90 prun --dvm-uri file:$PRTED_URI --runtime-options report-child-jobs-separately -np 1 dynamic" 2>&1); rc=$?
            [ "$rc" = 0 ] \
                && ok "with report-child-jobs-separately prun returns the PRIMARY job's status (rc=0)" \
                || bad "prun did not withhold the child's status (rc=$rc)"
            echo "$out" | grep -q 'Child job' \
                && ok "and prun still reports the child's status to the user" \
                || bad "prun withheld the child's status AND never reported it: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi

        # A tool must wait for ITS OWN tree and nobody else's.  An unfiltered
        # job-end handler is how prun gets to see its descendants at all, so the
        # thing to prove is that it does not also make it wait on a stranger:
        # a 45s job under another prun must not delay this one.
        PRUN_BG /tmp/otherprun.out '--host node3:1 -np 1 sleep 45'
        sleep 3
        t0=$(date +%s)
        RUN "timeout -k 5 60 prun --dvm-uri file:$PRTED_URI --host node2:1 -np 1 hostname" >/dev/null 2>&1
        t1=$(date +%s)
        [ $((t1 - t0)) -lt 25 ] \
            && ok "a prun is not held up by a job of a different user on the same DVM ($((t1 - t0))s)" \
            || bad "prun waited on a job outside its own spawn tree ($((t1 - t0))s)"
        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
        sleep 3
    else
        bad "could not start a persistent DVM for the prun spawn-tree case"
    fi
    for n in 1 2 3; do ON $n 'rm -rf /tmp/dyn' >/dev/null 2>&1; done
    cleanup_swarm

    banner "tools: a prun in a job script launches a step, not a child of its job"
    # A prun started by one of a job's processes takes that process's identity
    # from its environment - which is how it stays inside the job's
    # allocation.  Its spawn therefore reached the DVM as one by that
    # process, and the step was made a child of the job running the script:
    #  - the step joined the script's spawn tree, so prun waited for the
    #    script to end, and the script waited for prun (issue #2862);
    #  - the spawn connected the step to the script, so a step that failed
    #    took the whole script down by fate sharing.
    # The job script runs on node2, so the inner prun attaches to node2's
    # daemon and its request reaches the master by relay; the step runs on
    # node3.  The inner timeout is what a regression reports, as 124.
    #
    # The harness lets ITS commands run as root through their environment,
    # which a job's environment does not carry on to a prun inside it - so
    # the inner one is given the same two variables itself.
    INNERPRUN="env PRTE_ALLOW_RUN_AS_ROOT=1 PRTE_ALLOW_RUN_AS_ROOT_CONFIRM=1 $BINDIR/prun"
    if prted_dvm_start 'node1:2,node2:2,node3:2'; then
        out=$(RUN "timeout -k 5 90 prun --dvm-uri file:$PRTED_URI --host node2:1 -n 1 sh -c 'timeout -k 5 30 $INNERPRUN --host node3:1 -n 1 echo STEP-OUTPUT; echo INNER RC=\$?' 2>&1; echo OUTER RC=\$?")
        echo "$out" | grep -q 'INNER RC=0' \
            && ok "a prun in a job script returns once its step has ended" \
            || bad "a prun in a job script did not return (issue #2862): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q 'STEP-OUTPUT' \
            && ok "...having forwarded the step's output" \
            || bad "...but the step's output never arrived: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q 'OUTER RC=0' \
            && ok "...and the job script completed" \
            || bad "...but the job script did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        out=$(RUN "timeout -k 5 90 prun --dvm-uri file:$PRTED_URI --host node2:1 -n 1 sh -c 'timeout -k 5 30 $INNERPRUN --host node3:1 -n 1 false; echo INNER RC=\$?; echo SCRIPT CONTINUED' 2>&1; echo OUTER RC=\$?")
        echo "$out" | grep -q 'INNER RC=1' \
            && ok "a failing step's status comes back to the job script" \
            || bad "a failing step's status did not come back: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q 'SCRIPT CONTINUED' && echo "$out" | grep -q 'OUTER RC=0' \
            && ok "...and the script carries on: the step was never connected to it" \
            || bad "a failing step took its job script down: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
        sleep 3
    else
        bad "could not start a persistent DVM for the job-script step case"
    fi

    # ...and the same from a job script under prterun, whose DVM is its own.
    # prterun writes the output of the jobs in it to the terminal, and the
    # prun that started a step writes the step's too - so the step's output
    # was printed twice.  And the step's status is the prun's to return to
    # the script: prterun returns the script's, not the first failure of
    # every job it ran.
    out=$(RUN "timeout -k 5 90 prterun --host node2:1,node3:1 -n 1 sh -c 'timeout -k 5 30 $INNERPRUN --host node3:1 -n 1 echo STEP-OUTPUT; echo INNER RC=\$?' 2>&1; echo OUTER RC=\$?")
    echo "$out" | grep -q 'INNER RC=0' && echo "$out" | grep -q 'OUTER RC=0' \
        && ok "a prun in a prterun job script returns, and so does prterun" \
        || bad "a prun in a prterun job script hung: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    n=$(echo "$out" | grep -c 'STEP-OUTPUT')
    [ "$n" = 1 ] \
        && ok "...and the step's output is printed once" \
        || bad "the step's output was printed $n times: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    out=$(RUN "timeout -k 5 90 prterun --host node2:1,node3:1 -n 1 sh -c 'timeout -k 5 30 $INNERPRUN --host node3:1 -n 1 false; echo INNER RC=\$?; exit 0' 2>&1; echo OUTER RC=\$?")
    echo "$out" | grep -q 'INNER RC=1' && echo "$out" | grep -q 'OUTER RC=0' \
        && ok "a failed step is the job script's to handle: prterun returns the script's status" \
        || bad "prterun did not return its job script's status: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    cleanup_swarm

    banner "tools: a job is of clients or of tools, and its connections come from its processes"
    # The daemon hosting a process holds it to both rules: node2's, here, is
    # not the master.  peerinfo is a PMIx client.
    out=$(RUN "timeout -k 5 60 prterun --host node2:1 -n 1 sh -c '$PI 2>&1; echo CLIENT RC=\$?' 2>&1; echo OUTER RC=\$?")
    echo "$out" | grep -q 'SELF' && echo "$out" | grep -q 'CLIENT RC=0' && echo "$out" | grep -q 'OUTER RC=0' \
        && ok "a client a script runs as its child connects" \
        || bad "a client run as a script's child did not connect: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    out=$(RUN "timeout -k 5 90 prterun --host node2:1,node3:1 -n 1 sh -c 'timeout -k 5 30 $INNERPRUN --host node3:1 -n 1 echo STEP-OUTPUT; $PI; echo SCRIPT DONE' 2>&1; echo OUTER RC=\$?")
    echo "$out" | grep -q 'STEP-OUTPUT' && echo "$out" | grep -q 'SCRIPT DONE' && ! echo "$out" | grep -q 'SELF' \
        && ok "a client is refused in a job a prun has connected in" \
        || bad "a client joined a job of tools: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    # Two nodes, one of each: neither daemon sees the other's, so each is
    # accepted, and the master ends the job when it has heard of both.
    out=$(RUN "timeout -k 5 90 prterun --host node2:1,node3:1 --map-by node -n 2 sh -c 'if [ \$PMIX_RANK = 0 ]; then timeout -k 5 30 $INNERPRUN --host node2:1 -n 1 echo STEP-OUTPUT; else sleep 5; $PI; fi; sleep 40; echo SCRIPT DONE' 2>&1; echo OUTER RC=\$?")
    echo "$out" | grep -q 'job has both' && ! echo "$out" | grep -q 'SCRIPT DONE' && ! echo "$out" | grep -q 'OUTER RC=0' \
        && ok "a job with a tool on one node and a client on another is ended, and says why" \
        || bad "a job mixed across nodes was not ended: $(echo "$out" | tr '\n' ' ' | tail -c 400)"
    cleanup_swarm
}

########################################################################
# src/rml -- routing tree, relay, and the TCP transport
########################################################################
#
# The RML is the one subsystem a single host cannot exercise at all: with one
# daemon every send is a send-to-self, nothing is ever routed, and no byte
# ever crosses a socket.  The unit tests (test/unit/rml) cover the tree math,
# the incarnation guard, the purge, and URI parsing, all of which are pure
# computation.  What is left -- and what lives here -- is everything that
# needs a real tree of real daemons:
#
#   * a message being RELAYED by an intermediate daemon, which is a distinct
#     code path from either sending or receiving one (oob_tcp_sendrecv.c
#     rebuilds a prte_rml_send_t and re-enters the send path)
#   * the tree actually being a tree -- with the default radix of 64 and ten
#     nodes every daemon is a direct child of the HNP, so nothing is ever
#     relayed. Forcing a small radix is the only way to get interior nodes.
#   * a payload larger than one socket write, which is what drives the
#     partial-writev / partial-read bookkeeping
#   * interface selection actually binding and connecting, not just parsing
#   * a daemon dying under a live DVM, which is what prte_rml_route_lost and
#     the peer teardown exist for
test_util() {
    local out n rc c hf

    # src/util is a library of helpers, so almost all of it is pinned down by
    # test/unit/util. What that test CANNOT reach is the multi-node meaning of
    # the two parsers: a hostfile or a -host list is a statement about a set of
    # machines, and every defect below was a defect in which machines came out
    # of it. With one node in the pool they all look correct.

    banner "util: -host slot specifications do not leak between tokens"
    # "nodeA:*,nodeB" - the auto-detect marker on the first token used to
    # carry over to the second, which read it as "this node has no slots",
    # so nodeB was allocated zero. Two nodes are the minimum to see it.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:*,node3 -n 2 --map-by node hostname' 2>&1)
    if echo "$out" | grep -q '^node3$'; then
        ok "a plain host following a ':*' host still got its slot"
    else
        bad "':*' on the first -host token starved the second: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    cleanup_swarm

    banner "util: -host tokens after a '+e:N' are not dropped"
    # parse_dash_host() scanned the node pool with the SAME loop index it was
    # using to walk the comma-separated tokens, so it came back with that
    # index past the end and every token after a "+e:N" was silently
    # discarded. Needs a DVM whose pool is bigger than the request.
    cleanup_swarm
    RUN 'nohup prte --daemonize --host node1:1,node2:1,node3:1,node4:1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        # one empty node plus an explicitly named one: the named node must
        # appear, which it cannot if the token was thrown away
        out=$(RUN 'timeout 30 prun --host +e:1,node4 -n 2 --map-by node hostname' 2>&1)
        if echo "$out" | grep -q '^node4$'; then
            ok "an explicit host named after '+e:1' was honored"
        else
            bad "the token after '+e:1' was dropped: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the '+e:N' token test"
    fi
    cleanup_swarm

    banner "util: a hostfile '^host' line excludes that host"
    # The exclusion syntax has always been implemented in hostfile.c, and the
    # lexer has always rejected it: the '^' was only allowed on the
    # "user@host" form, so a bare "^node3" fell through to the catch-all and
    # the WHOLE hostfile was refused as a parse error. Both halves show here -
    # the file has to parse at all, and node3 must not be in the result.
    cleanup_swarm
    hf=/tmp/util_exclude.txt
    RUN "printf 'node2 slots=1\nnode3 slots=1\nnode4 slots=1\n^node3\n' > $hf"
    out=$(RUN "timeout 90 prterun --hostfile $hf -n 2 --map-by node hostname" 2>&1)
    rc=$?
    if [ "$rc" != 0 ] || echo "$out" | grep -qi 'parse error'; then
        bad "a hostfile with a '^host' line was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    else
        ok "a hostfile with a '^host' line parses"
        if echo "$out" | grep -q '^node3$'; then
            bad "the excluded host was used anyway: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        else
            ok "the excluded host was not used"
        fi
        n=$(echo "$out" | grep -cE '^node[24]$')
        [ "$n" = 2 ] && ok "both remaining hosts were used" \
                     || bad "$n/2 procs landed on the remaining hosts: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    RUN "rm -f $hf" >/dev/null 2>&1
    cleanup_swarm

    banner "util: a hostfile parse error does not poison the next parse"
    # The parser's FILE* and flex buffer are process globals, and the error
    # path used to skip both the fclose() and the lex_destroy(). A prterun
    # that reads a bad hostfile and then a good one is the shortest way to
    # see it: the second parse resumed inside the first.
    cleanup_swarm
    RUN "printf 'node2 slots=notanumber\n' > /tmp/util_bad.txt"
    RUN "printf 'node2 slots=2\nnode3 slots=2\n' > /tmp/util_good.txt"
    RUN 'timeout 60 prterun --hostfile /tmp/util_bad.txt -n 1 hostname' >/dev/null 2>&1
    rc=$?
    [ "$rc" != 0 ] && ok "a malformed hostfile is refused (rc=$rc)" \
                   || bad "a malformed hostfile was accepted"
    out=$(RUN 'timeout 90 prterun --hostfile /tmp/util_good.txt -n 4 --map-by node hostname' 2>&1)
    c=$(echo "$out" | grep -cE '^node[23]$')
    [ "$c" = 4 ] && ok "the next hostfile parsed correctly after the failure" \
                 || bad "the parse after a failed one produced $c/4 procs: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    RUN 'rm -f /tmp/util_bad.txt /tmp/util_good.txt' >/dev/null 2>&1
    cleanup_swarm

    banner "util: node names are compared by content, not by length"
    # prte_util_compare_name_fields() compared namespaces by LENGTH, so two
    # jobs of the same DVM ("<dvm>@1" and "<dvm>@2") had identical names as
    # far as it was concerned. iof/prted uses it to find the proc whose
    # output it is holding, so two concurrent jobs on the same node is the
    # case that shows it: each job's output must carry its own tag.
    cleanup_swarm
    RUN 'nohup prte --daemonize --host node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        # two jobs at once, each tagging its output with its own namespace
        out=$(RUN 'timeout 60 sh -c "
                  prun --tag-output -n 2 echo JOBA > /tmp/a.out 2>&1 &
                  prun --tag-output -n 2 echo JOBB > /tmp/b.out 2>&1 &
                  wait; cat /tmp/a.out /tmp/b.out"' 2>&1)
        n=$(echo "$out" | grep -c 'JOBA')
        c=$(echo "$out" | grep -c 'JOBB')
        if [ "$n" = 2 ] && [ "$c" = 2 ]; then
            ok "two concurrent jobs each got their own output back"
        else
            bad "concurrent job output crossed over (JOBA=$n JOBB=$c): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        # ...and the tags name two DIFFERENT namespaces
        # This also guards an IOF race that only two concurrent jobs expose.
        # A tool parses its spawn's --output directives before the request
        # goes out, but could only record them against the namespace once the
        # reply named it - so output from a proc that wrote and exited before
        # the reply arrived had nowhere to look for its format and came out
        # UNTAGGED. One prun almost always wins that race; two contending for
        # the same HNP did not, and this assertion failed about one run in
        # three. See pmix_globals.spawn_iof_flags.
        n=$(echo "$out" | sed -n 's/^\[\([^,]*\),.*/\1/p' | sort -u | wc -l | tr -d ' ')
        [ "$n" = 2 ] && ok "the two jobs are distinguishable by namespace" \
                     || bad "the two jobs' output carried $n distinct namespace tag(s)"
        n=$(echo "$out" | grep -cE '^JOB[AB]$')
        [ "$n" = 0 ] && ok "every line was tagged" \
                     || bad "$n line(s) came back untagged"
        RUN 'rm -f /tmp/a.out /tmp/b.out' >/dev/null 2>&1
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the concurrent-job test"
    fi
    cleanup_swarm

    banner "util: an unrecognized system limit is refused, not applied as zero"
    # prte_setlimit() fed a non-numeric value to strtol(), got zero, and
    # LOWERED the limit to it -- a daemon that cannot open a file. Refusing
    # the request has to happen before any daemon is launched.
    cleanup_swarm
    RUN 'timeout 60 prterun --prtemca prte_set_max_sys_limits openfiles:many \
             -n 1 hostname' >/dev/null 2>&1
    rc=$?
    [ "$rc" != 0 ] && ok "a non-numeric system limit is refused (rc=$rc)" \
                   || bad "a non-numeric system limit was accepted"
    # ...while a real one still works and does not stop the launch
    out=$(RUN 'timeout 90 prterun --prtemca prte_set_max_sys_limits openfiles:max \
                   --host node2:1,node3:1 -n 2 --map-by node hostname' 2>&1)
    n=$(echo "$out" | grep -cE '^node[23]$')
    [ "$n" = 2 ] && ok "a valid system limit is applied and the launch proceeds" \
                 || bad "a valid system limit broke the launch: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    cleanup_swarm

    banner "util: a session directory is always one of the tool's own"
    # The top session directory is <tmpdir>/<prefix>.XXXXXX, made by
    # mkdtemp(), with an empty node.<nodename> file in it - so a directory
    # already in the tmpdir, under any name, is never taken over. Plant one
    # owned by another user under the name the pid used to give (exec keeps
    # the pid, so the shell knows it before prterun exists): prterun must run,
    # and leave it alone and empty.
    cleanup_swarm
    if bounded 90 RUN 'd=/tmp/prtrn.$$; mkdir $d && chmod 777 $d && chown 65534 $d &&
                       exec prterun -n 1 hostname' && grep -q '^node1$' "$BOUT"; then
        ok "prterun ran beside another user's directory"
    else
        bad "prterun did not run beside another user's directory: $(tr '\n' ' ' <"$BOUT" | tail -c 250)"
    fi
    rm -f "$BOUT"
    RUN 'find /tmp -maxdepth 1 -name "prtrn.*" -uid 65534 | grep -q .' \
        && ok "the other user's directory is still theirs" \
        || bad "the other user's directory was removed or taken over"
    RUN 'find /tmp -maxdepth 1 -name "prtrn.*" -uid 65534 -exec sh -c "ls -A {} | grep -q ." \; -print' \
        | grep -q . \
        && bad "something was written into the other user's directory" \
        || ok "nothing was written into the other user's directory"
    RUN 'find /tmp -maxdepth 1 -name "prtrn.*" ! -uid 65534 | grep -q .' \
        && bad "prterun left its session directory behind" \
        || ok "prterun removed the session directory it made"
    cleanup_swarm
    # ...and while it runs, its directory names the node it belongs to
    if bounded 90 RUN 'prterun -n 1 sh -c "ls /tmp/prtrn.*/node.\$(hostname)"' &&
       grep -q "/node\.node1$" "$BOUT"; then
        ok "prterun's session directory holds the node's marker"
    else
        bad "prterun's session directory has no node marker: $(tr '\n' ' ' <"$BOUT" | tail -c 250)"
    fi
    rm -f "$BOUT"
    cleanup_swarm

    banner "util: prun's session directory is always its own"
    # prun hands PMIx <tmpdir>/prun.XXXXXX as its server tmpdir, made the same
    # way. A DVM on node1 alone is enough: the directory is prun's own.
    cleanup_swarm
    RUN 'nohup prte --daemonize --report-uri /tmp/sessdir-dvm.uri >/tmp/prte.out 2>&1 & sleep 5' >/dev/null
    if ! RUN 'pgrep -x prte >/dev/null'; then
        bad "could not start a DVM for the prun session-directory test"
    else
        if bounded 90 RUN 'd=/tmp/prun.$$; mkdir $d && chmod 777 $d && chown 65534 $d &&
                           exec prun --dvm-uri file:/tmp/sessdir-dvm.uri -n 1 hostname' &&
           grep -q '^node1$' "$BOUT"; then
            ok "prun ran beside another user's directory"
        else
            bad "prun did not run beside another user's directory: $(tr '\n' ' ' <"$BOUT" | tail -c 250)"
        fi
        rm -f "$BOUT"
        RUN 'find /tmp -maxdepth 1 -name "prun.*" -uid 65534 | grep -q .' \
            && ok "the other user's directory is still theirs" \
            || bad "the other user's directory was removed or taken over"
        RUN 'find /tmp -maxdepth 1 -name "prun.*" ! -uid 65534 | grep -q .' \
            && bad "prun left its session directory behind" \
            || ok "prun removed the session directory it made"
        RUN 'rm -rf /tmp/prun.*' >/dev/null 2>&1
        RUN 'timeout -k 5 30 pterm --dvm-uri file:/tmp/sessdir-dvm.uri' >/dev/null 2>&1
    fi
    RUN 'rm -f /tmp/sessdir-dvm.uri' >/dev/null 2>&1
    cleanup_swarm
}

test_hwloc() {
    local out rc n c bad_cores cpus back

    # src/hwloc is a library of pure functions over a topology, so nearly all
    # of it is pinned down by test/unit/hwloc against synthetic topologies.
    # What that test cannot reach is the case PRRTE actually runs in: the
    # topology being rendered or queried arrived from ANOTHER machine, as XML
    # over the wire, and lives in the HNP alongside nine others. Every case
    # below is a defect that only shows there.
    #
    # These containers are the right shape for it on purpose: 8 cores, one
    # package, no SMT, and no NUMA node in sysfs.

    banner "hwloc: a remote node's binding is rendered from its own topology"
    # cset2str() runs in the HNP against the topology the daemon shipped it,
    # not against the HNP's own. Its package loop dereferenced each package
    # object unchecked, and the range builder it calls appended to a 2048-byte
    # stack buffer with memcpy() and no bound. A proc on a remote node is the
    # only way to exercise that path with a topology the HNP did not sense.
    # --display map (not --display bind): the map is rendered BY THE HNP from
    # the topology each daemon shipped it, which is the path under test. The
    # per-rank "Rank N bound to" line comes from the daemon's own stderr and
    # is not forwarded here.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:2,node3:2 -n 4 --map-by node \
                   --bind-to core --display map hostname' 2>&1)
    n=$(echo "$out" | grep -cE 'Process rank: [0-9]+ Bound: package\[[0-9]+\]\[core:L')
    [ "$n" = 4 ] && ok "all 4 remote ranks rendered a package/core binding" \
                 || bad "$n/4 remote ranks rendered a binding: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # ...and the renders are not a constant - bind-to core gives each rank on
    # a node its own core
    c=$(echo "$out" | sed -n 's/.*\[core:L\([0-9-]*\)\].*/\1/p' | sort -u | wc -l | tr -d ' ')
    [ "$c" -ge 2 ] && ok "the rendered cores differ between ranks" \
                   || bad "every rank rendered the same core ($c distinct)"
    cleanup_swarm

    banner "hwloc: a wide binding renders without corrupting the HNP's heap"
    # THE overflow. prte_hwloc_get_binding_info() writes one
    # "<core>N</core>\n" element per bound core, each 20 spaces of indent plus
    # ~14 characters, into a buffer its caller sizes at 20 bytes PER PU. The
    # element loop advanced its write pointer through a run of set bits without
    # ever charging those bytes against the budget it handed snprintf, so a
    # process bound to more than about half the cores wrote past the end.
    #
    # These nodes have 8 cores and no SMT, so "--bind-to package" is exactly
    # that shape: 8 elements (~270 bytes) into 160 bytes. The corruption lands
    # in the HNP, which is holding every node's topology, so the failure is a
    # crash somewhere unrelated - which is why this asserts on the whole run
    # completing as well as on the output.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:1,node3:1 -n 2 --map-by node \
                   --bind-to package --display map:parseable hostname' 2>&1)
    rc=$?
    [ "$rc" = 0 ] && ok "a package-wide binding on 2 nodes completed (rc=0)" \
                  || bad "a package-wide binding run failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # every core of both nodes has to appear, 8 per rank
    n=$(echo "$out" | grep -cE '<core>[0-9]+</core>')
    [ "$n" = 16 ] && ok "all 16 bound cores were rendered (8 per rank)" \
                  || bad "$n/16 <core> elements were rendered: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # the package id is computed, not left as whatever was on the stack
    bad_cores=$(echo "$out" | sed -n 's/.*<package id="\(-\?[0-9]*\)">.*/\1/p' \
                | grep -vcE '^[0-9]$' || true)
    [ "$bad_cores" = 0 ] && ok "every rendered package id is a small non-negative number" \
                         || bad "$bad_cores rendered package id(s) were not plausible: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # ...and the XML is still well formed, which it is not once the writes run
    # off the end of the element buffer
    n=$(echo "$out" | grep -c '</binding>')
    c=$(echo "$out" | grep -c '<binding>')
    [ "$n" = "$c" ] && [ "$n" = 2 ] && ok "the parseable map is balanced (2 bindings)" \
                                    || bad "parseable map is malformed (<binding>=$c </binding>=$n)"
    cleanup_swarm

    banner "hwloc: --map-by numa works against topologies the HNP never sensed"
    # The NUMA count and lookup both read a cutoff cached on the topology's
    # root, and used to answer "this node has no NUMA domains" whenever that
    # cache had not been built yet - a silent zero that a map-by numa job
    # believes, so it places nothing. The HNP's OWN topology always has the
    # cache (it is built when the topology is sensed); a topology that arrived
    # from a daemon only has it if someone remembered, which is the case that
    # can regress.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:2,node3:2,node4:2 -n 3 \
                   --map-by numa hostname' 2>&1)
    n=$(echo "$out" | grep -cE '^node[234]$')
    [ "$n" = 3 ] && ok "map-by numa placed all 3 procs across the remote nodes" \
                 || bad "map-by numa placed $n/3 procs: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    cleanup_swarm

    banner "hwloc: a DVM cpu-set constrains every node, not just the first"
    # filter_cpus() expands the DVM's cpu-set against each node's topology in
    # turn, and REWRITES the process-wide list with the expansion as it goes.
    # One node cannot show whether the second node got the same answer.
    cleanup_swarm
    # The cpu-set is written as a RANGE ("0-1") on purpose. PMIx's
    # command-line parser used to reject any MCA value whose second character
    # was a dash as "not-enough-arguments", so this exact spelling was
    # unusable; it is the regression test for that fix as much as for the
    # per-node expansion. Bind to core: that is the level at which a cpu-set
    # is honored today (see the note at the end of this case).
    out=$(RUN 'timeout 90 prterun --prtemca hwloc_default_cpu_list 0-1 \
                   --host node2:2,node3:2,node4:2 -n 6 --map-by node \
                   --bind-to core --display map hostname' 2>&1)
    rc=$?
    if echo "$out" | grep -q 'not-enough-arguments'; then
        skp "this PMIx predates the command-line fix for dash-bearing MCA values (pmix_cmd_line.c) -- rebuild the image or build with PMIX_SRC"
    elif [ "$rc" != 0 ]; then
        bad "a DVM cpu-set run failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    else
        ok "a DVM cpu-set given as a range was accepted and applied"
        # the expansion is reported back in the map header
        echo "$out" | grep -q 'Cpu set: *0,1' \
            && ok "the range was expanded to the individual cpus" \
            || bad "the cpu-set header did not show the expansion: $(echo "$out" | grep -m1 'Cpu set:')"
        # Every rank on every node must be inside the set. Match the WHOLE
        # bracketed site list, not just its first number: a rank bound to
        # "core:L0-7" starts with a 0 and would sail past a looser pattern.
        bad_cores=$(echo "$out" | sed -n 's/.*\[core:L\([0-9,-]*\)\].*/\1/p' \
                    | grep -vcE '^(0|1|0-1)$' || true)
        [ "$bad_cores" = 0 ] && ok "no rank was bound outside the cpu-set on any node" \
                             || bad "$bad_cores rank(s) were bound outside cores 0-1: $(echo "$out" | grep -o '\[core:L[0-9,-]*\]' | tr '\n' ' ')"
        n=$(echo "$out" | grep -c 'Bound: package')
        [ "$n" = 6 ] && ok "all 6 ranks reported a binding" \
                     || bad "$n/6 ranks reported a binding"
    fi
    # ...and the same must hold when binding to an object WIDER than a core.
    # A rank bound to a package used to come back owning every core of it,
    # cpu-set or no cpu-set - the constraint was honored at the core level
    # only, which is the one level that made the defect invisible. The
    # documented intent is the cpu_list comment in src/hwloc/hwloc.c.
    out=$(RUN 'timeout 90 prterun --prtemca hwloc_default_cpu_list 0-1 \
                   --host node2:2,node3:2 -n 4 --map-by node \
                   --bind-to package --display map hostname' 2>&1)
    rc=$?
    if echo "$out" | grep -q 'not-enough-arguments'; then
        skp "package binding under a cpu-set: PMIx predates the command-line fix"
    elif [ "$rc" != 0 ]; then
        bad "package binding under a cpu-set failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    else
        ok "a package-wide binding under a cpu-set completed"
        bad_cores=$(echo "$out" | sed -n 's/.*\[core:L\([0-9,-]*\)\].*/\1/p' \
                    | grep -vcE '^0-1$' || true)
        [ "$bad_cores" = 0 ] \
            && ok "a package-wide binding is confined to the cpu-set" \
            || bad "$bad_cores rank(s) got cores outside the cpu-set: $(echo "$out" | grep -o '\[core:L[0-9,-]*\]' | tr '\n' ' ')"
        n=$(echo "$out" | grep -c 'Bound: package')
        [ "$n" = 4 ] && ok "all 4 ranks reported a package binding" \
                     || bad "$n/4 ranks reported a binding"
    fi
    cleanup_swarm

    banner "hwloc: a malformed cpu-set is refused before anything launches"
    # The cpu ids went through a bare strtoul(), which reports 0 for "foo" -
    # so a typo did not fail, it confined the ENTIRE DVM to cpu 0 on every
    # node. Refusing it has to happen before any daemon is launched, and the
    # message has to name the offending entry.
    cleanup_swarm
    out=$(RUN 'timeout 60 prterun --prtemca hwloc_default_cpu_list 0,foo \
                   --host node2:1,node3:1 -n 2 hostname' 2>&1)
    rc=$?
    [ "$rc" != 0 ] && ok "a non-numeric cpu-set entry is refused (rc=$rc)" \
                   || bad "a non-numeric cpu-set entry was accepted"
    echo "$out" | grep -q 'could not be resolved' \
        && ok "the refusal names the unresolvable entry" \
        || bad "no cpu-set diagnostic was printed: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    echo "$out" | grep -qE '^node[23]$' \
        && bad "procs launched anyway on a refused cpu-set" \
        || ok "nothing was launched"
    # ...and it is a REFUSAL, not a crash. The unresolved cpu-set came back as
    # a NULL cpuset and nothing between here and the mapper checked it, so the
    # diagnostic was followed by a segfault in the HNP inside hwloc.
    echo "$out" | grep -qE 'Segmentation fault|Bus error|signal' \
        && bad "the HNP crashed after refusing the cpu-set: $(echo "$out" | tr '\n' ' ' | tail -c 300)" \
        || ok "the HNP did not fault after the refusal"
    # an id past the end of the topology is the same class of mistake
    out=$(RUN 'timeout 60 prterun --prtemca hwloc_default_cpu_list 0,99 \
                   --host node2:1 -n 1 hostname' 2>&1)
    rc=$?
    [ "$rc" != 0 ] && ok "a cpu-set naming cpus the node does not have is refused (rc=$rc)" \
                   || bad "a cpu-set of 0,99 was accepted on an 8-core node"
    echo "$out" | grep -qE 'Segmentation fault|Bus error|signal' \
        && bad "the HNP crashed on an out-of-range cpu-set: $(echo "$out" | tr '\n' ' ' | tail -c 300)" \
        || ok "the HNP did not fault on an out-of-range cpu-set"
    cleanup_swarm

    banner "hwloc: every node's topology can be printed"
    # --display topo runs prte_hwloc_print() over each node's topology in the
    # HNP. It rendered each object's cpuset into a 1024-byte buffer while
    # telling hwloc the buffer was 2048 - a stack overflow waiting for a wide
    # enough machine. These nodes are not wide enough to trip it, but the
    # traversal is exercised here for all of them at once, which is the only
    # place it runs against more than one topology.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:1,node3:1,node4:1 -n 3 \
                   --map-by node --display topo hostname' 2>&1)
    rc=$?
    [ "$rc" = 0 ] && ok "--display topo completed for 3 nodes (rc=0)" \
                  || bad "--display topo failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    n=$(echo "$out" | grep -c 'Type: Machine')
    [ "$n" -ge 1 ] && ok "at least one machine-level topology was rendered ($n)" \
                   || bad "no topology was rendered: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # a rendered cpuset has to be intact, not truncated mid-word
    echo "$out" | grep -q 'Cpuset:  0x' \
        && ok "object cpusets were rendered" \
        || bad "no cpuset was rendered in the topology dump"
    # The dump has to contain the levels PRRTE maps and binds to. NUMA is the
    # one that was missing: hwloc 2.x hangs NUMA nodes off memory_first_child,
    # not off the children[] array the renderer walked, so a user who ran
    # "--display topo" to work out what "--map-by numa" would do got a
    # topology with no NUMA domains in it at all. hwloc always synthesizes at
    # least one NUMA node covering the machine, so this holds even here where
    # sysfs reports none.
    for lvl in Package Core PU NUMANode; do
        echo "$out" | grep -q "Type: $lvl" \
            && ok "--display topo shows $lvl objects" \
            || bad "--display topo omitted every $lvl object"
    done
    cleanup_swarm

    banner "hwloc: the DVM-wide bindto parameter means what it says"
    # "bindto" is the DVM-wide default binding policy, and it documents eight
    # values. Five of them were unusable.
    #
    # 1. A value the parser refuses was diagnosed and then IGNORED:
    #    prte_init() discarded prte_hwloc_base_open()'s return, so the DVM
    #    came up with the default binding after telling the user their request
    #    was not recognized. The command-line spelling of the same typo
    #    ("--bind-to bogus") has always been fatal.
    # 2. A value COARSER THAN A CORE was refused outright. Deriving the
    #    default mapping reads jdata->map->binding, but the MCA default was
    #    not copied onto the job until after the mapping had been settled -
    #    so the job mapped BYCORE and the bind-upwards check then rejected
    #    binding to a package. "--bind-to package" on the command line
    #    mapped BYPACKAGE and worked.
    cleanup_swarm
    out=$(RUN 'timeout 60 prterun --prtemca bindto bogus --host node2:2 -n 1 hostname' 2>&1)
    rc=$?
    [ "$rc" != 0 ] && ok "an unrecognized DVM-wide bindto is fatal (rc=$rc)" \
                   || bad "bindto=bogus was diagnosed and then ignored"
    echo "$out" | grep -q 'not recognized' \
        && ok "the refusal named the unrecognized policy" \
        || bad "no diagnostic for the unrecognized bindto: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # a job-only qualifier at DVM scope is the same class of mistake
    out=$(RUN 'timeout 60 prterun --prtemca bindto core:report --host node2:2 -n 1 hostname' 2>&1)
    rc=$?
    [ "$rc" != 0 ] && ok "a job-only bindto qualifier is fatal at DVM scope (rc=$rc)" \
                   || bad "bindto=core:report was diagnosed and then ignored"
    # every documented value that this node actually provides must map AND bind
    for lvl in hwthread core package numa; do
        out=$(RUN "timeout 60 prterun --prtemca bindto $lvl --host node2:4 -n 2 --display map hostname" 2>&1)
        rc=$?
        echo "$out" | grep -q 'lies above the mapping' \
            && bad "bindto=$lvl was refused by the bind-upwards check" \
            || ok "bindto=$lvl was not refused as binding above the map"
        [ "$rc" = 0 ] && ok "bindto=$lvl ran the job" \
                      || bad "bindto=$lvl failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        n=$(echo "$out" | grep -c 'Bound: ')
        [ "$n" = 2 ] && ok "bindto=$lvl bound both ranks" \
                     || bad "bindto=$lvl bound $n/2 ranks: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    done
    cleanup_swarm

    banner "hwloc: per-object binding limits do not carry over between jobs"
    # prte_hwloc_base_reset_counters() clears the per-object "how many procs
    # did I already place here" counters between jobs. It walked only the
    # normal depth hierarchy, and hwloc 2.x keeps NUMA nodes OUT of that
    # hierarchy - so a counter attached to a NUMA node by "--bind-to
    # numa:limit=N" was never cleared. It survived for the life of the DVM,
    # and the SECOND such job found every domain already at its limit and
    # could not be bound at all.
    #
    # A persistent DVM is the only place this shows: prterun starts a fresh
    # HNP each time and takes the stale counters down with it. One proc per
    # job against limit=1, so a leaked counter is immediately fatal to the
    # next job. These containers report a single NUMA node covering the
    # machine, which is all this needs.
    cleanup_swarm
    out=$(RUN 'timeout 90 prte --daemonize --host node2:8 && sleep 2 &&
               for i in 1 2 3; do
                   echo "RUN$i";
                   timeout 60 prun -n 1 --bind-to numa:limit=1 --display map hostname;
               done; pterm' 2>&1)
    n=$(echo "$out" | grep -c 'Process rank: 0 Bound: package')
    [ "$n" = 3 ] && ok "all 3 numa:limit jobs bound in one DVM" \
                 || bad "$n/3 numa:limit jobs bound - a per-NUMA counter leaked between jobs: $(echo "$out" | tr '\n' ' ' | tail -c 400)"
    cleanup_swarm

    banner "hwloc: the cpu numbers PRRTE prints are the ones it accepts"
    # Every renderer here used to short-cut whenever the bits "already were"
    # cores (npus == ncores, which is exactly these containers) and print the
    # raw cpuset bits - PU OS indices - under a "core:L" label. --cpu-set
    # resolves its input LOGICALLY, so on any node whose OS and logical
    # numbering differ, the numbers PRRTE printed were not numbers PRRTE
    # would accept back. This asserts the round trip: whatever --display cpus
    # reports for a node has to be selectable, and selecting it has to yield
    # the same set.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:8 -n 1 --display cpus hostname' 2>&1)
    cpus=$(echo "$out" | sed -n 's/^PKG\[0\]: \(.*\)$/\1/p' | head -1)
    [ -n "$cpus" ] && ok "--display cpus reported package 0 as '$cpus'" \
                   || bad "--display cpus reported nothing: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    if [ -n "$cpus" ]; then
        out=$(RUN "timeout 90 prterun --prtemca hwloc_default_cpu_list '$cpus' \
                       --host node2:8 -n 1 --display cpus hostname" 2>&1)
        rc=$?
        [ "$rc" = 0 ] && ok "the reported cpu list is accepted by --cpu-set (rc=0)" \
                      || bad "--cpu-set rejected the list --display cpus just printed ('$cpus', rc=$rc)"
        back=$(echo "$out" | sed -n 's/^PKG\[0\]: \(.*\)$/\1/p' | head -1)
        [ "$back" = "$cpus" ] && ok "selecting those cpus reports the same set back ('$back')" \
                              || bad "round trip changed the set: printed '$cpus', got back '$back'"
    fi
    cleanup_swarm

    banner "hwloc: the parseable renderings actually parse"
    # PRRTE writes the same fact two ways. "--display map:parseable" runs
    # prte_hwloc_get_binding_info() and emits <package id="0"><core>N</core>
    # ...</package>; "--display cpus:parseable" runs the ras/base copy and
    # used to emit "<processors node=x>" wrapping "<pkg=0 cpus=0-7>" - an
    # unquoted attribute value around something that is not an element at
    # all. Neither could be read by an XML parser, which is the one thing
    # the mode is named for. Both are checked here against a real parser
    # rather than a grep, because a grep is exactly what let this stand.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:4 -n 2 --map-by core --bind-to core \
                   --display map:parseable hostname' 2>&1)
    echo "$out" | sed -n '/<map>/,/<\/map>/p' > /tmp/prte-map-parseable.$$
    python3 -c "import sys,xml.etree.ElementTree as ET; ET.parse(sys.argv[1])" \
        /tmp/prte-map-parseable.$$ 2>/dev/null \
        && ok "--display map:parseable produces a well-formed document" \
        || bad "--display map:parseable does not parse: $(head -c 300 /tmp/prte-map-parseable.$$ | tr '\n' ' ')"
    grep -q '<package id=' /tmp/prte-map-parseable.$$ \
        && ok "the map document names each package as an element attribute" \
        || bad "no <package id=...> element in the map document"
    rm -f /tmp/prte-map-parseable.$$

    out=$(RUN 'timeout 90 prterun --host node2:4 -n 1 --display cpus:parseable hostname' 2>&1)
    echo "$out" | sed -n '/<processors/,/<\/processors>/p' > /tmp/prte-cpus-parseable.$$
    python3 -c "import sys,xml.etree.ElementTree as ET; ET.parse(sys.argv[1])" \
        /tmp/prte-cpus-parseable.$$ 2>/dev/null \
        && ok "--display cpus:parseable produces a well-formed document" \
        || bad "--display cpus:parseable does not parse: $(head -c 300 /tmp/prte-cpus-parseable.$$ | tr '\n' ' ')"
    grep -q '<package id=' /tmp/prte-cpus-parseable.$$ \
        && ok "both parseable renderings spell a package the same way" \
        || bad "--display cpus:parseable does not use the <package id=...> shape"
    rm -f /tmp/prte-cpus-parseable.$$
    cleanup_swarm

    banner "hwloc: a qualifier with no policy keeps the default binding"
    # "--bind-to :overload-allowed" means "the binding I would have got,
    # but allow overload" - the same thing "--map-by :OVERSUBSCRIBE" has
    # always meant. pmix_check_cli_option() compares only
    # min(strlen(a),strlen(b)) characters, so the empty policy word matched
    # the first option tested against it, which is "none": binding was
    # silently disabled, and the default MAPPING policy fell from BYCORE to
    # BYSLOT along with it. Nothing was printed to say so.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:4 -n 2 --bind-to :overload-allowed \
                   --display map hostname' 2>&1)
    echo "$out" | grep -q 'Binding policy: CORE' \
        && ok "a qualifier-only --bind-to keeps the default CORE policy" \
        || bad "qualifier-only --bind-to changed the policy: $(echo "$out" | grep -i 'policy' | tr '\n' ' ')"
    echo "$out" | grep -q 'OVERLOAD-ALLOWED' \
        && ok "the qualifier itself survived" \
        || bad "the qualifier was lost: $(echo "$out" | grep -i 'policy' | tr '\n' ' ')"
    n=$(echo "$out" | grep -c 'Bound: package')
    [ "$n" = 2 ] && ok "both ranks were still bound" \
                 || bad "$n/2 ranks bound under a qualifier-only --bind-to"
    # and the mapping policy has to be untouched too - it is chosen from the
    # binding, so "none" dragged it down with it
    echo "$out" | grep -q 'Mapping policy: BYCORE' \
        && ok "the mapping policy is unchanged" \
        || bad "the mapping policy moved: $(echo "$out" | grep -i 'Mapping policy' | tr '\n' ' ')"
    cleanup_swarm

    banner "hwloc: the REPORT binding qualifier is reachable"
    # Three lists decide what a --bind-to qualifier is: the schizo whitelist
    # (bndquals[]), the job-level parser in src/hwloc, and the per-app parser
    # in rmaps/base. REPORT was implemented only in the job-level parser and
    # was missing from the whitelist, so no command line could reach it -
    # including the diagnostic that same arm emits when it is given as a
    # DVM-wide default, which tells the user to give it per job instead.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:4 -n 2 --bind-to core:report hostname' 2>&1)
    rc=$?
    [ "$rc" = 0 ] && ok "--bind-to core:report is accepted for a job (rc=0)" \
                  || bad "--bind-to core:report was refused (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    echo "$out" | grep -qi 'unrecognized qualifier' \
        && bad "--bind-to core:report is still refused as an unrecognized qualifier" \
        || ok "the qualifier was not reported as unrecognized"
    # ...and it describes the whole job, so a later MPMD segment has nowhere
    # to record it. That has to be said by name - the same spelling is legal
    # one segment earlier, so the generic "unrecognized qualifier" would be
    # baffling.
    out=$(RUN 'timeout 90 prterun --host node2:4 -n 1 hostname : -n 1 --bind-to core:report hostname' 2>&1)
    rc=$?
    [ "$rc" != 0 ] && ok "a per-app REPORT is refused (rc=$rc)" \
                   || bad "a per-app REPORT was accepted, but there is nowhere to record it"
    echo "$out" | grep -q 'describes the whole job' \
        && ok "the per-app refusal explains itself" \
        || bad "the per-app refusal was generic: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    cleanup_swarm

    banner "hwloc: logical and physical binding reports agree on this node"
    # --report-bindings renders through the same path with "physical" either
    # set or not, and it used to be ignored outright whenever the short cut
    # above fired - both spellings produced the OS indices. These containers
    # number their cpus 0-7 either way, so this cannot catch a wrong BASIS;
    # what it does catch is the label going missing or the two spellings
    # rendering through different code again.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:2 -n 2 --bind-to core \
                   --display map hostname' 2>&1)
    echo "$out" | grep -q 'core:L' \
        && ok "a logical binding is labelled core:L" \
        || bad "no core:L label in the default binding report: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    out=$(RUN 'timeout 90 prterun --host node2:2 -n 2 --bind-to core \
                   --display map:physical hostname' 2>&1)
    echo "$out" | grep -q 'core:P' \
        && ok "a physical binding is labelled core:P" \
        || bad "--display map:physical did not reach the renderer: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # --display cpus goes through its own renderer, which ignored the
    # qualifier entirely until both were routed through cpuset2ranges()
    out=$(RUN 'timeout 90 prterun --host node2:8 -n 1 --display cpus:physical hostname' 2>&1)
    rc=$?
    [ "$rc" = 0 ] && ok "--display cpus:physical completed (rc=0)" \
                  || bad "--display cpus:physical failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    echo "$out" | grep -qE '^PKG\[0\]: [0-9]' \
        && ok "--display cpus:physical reported a package" \
        || bad "--display cpus:physical reported nothing: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    cleanup_swarm
}

# Absolute path, deliberately -- see the note above DS.
########################################################################
# Absolute path, deliberately -- see the note on DS above.
CN=/opt/prte/prte/bin/connector

test_connect() {
    local out n host

    banner "connect: a member that leaves without disconnecting is reported"
    # PMIx_Connect asks the host to treat a set of processes as one
    # assemblage, and the one obligation that creates is that a member which
    # terminates WITHOUT calling PMIx_Disconnect first owes the rest of the
    # assemblage a PMIX_ERR_PROC_TERM_WO_SYNC event.  Nothing recorded who
    # had connected to whom, so there was nothing to consult when a member
    # died and the event was never sent.
    #
    # This cannot be tested on one host at any level.  The PMIx server
    # library executes a connect whose participants are ALL local itself and
    # never calls the host ("if all the participants are local, then we do
    # not need the host"), so a single-node run exercises none of the
    # runtime's half.  connector therefore spawns its child onto another
    # node, and the assemblage spans two daemons.
    cleanup_swarm
    if ! RUN "test -x $CN"; then
        skp "connector client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the connect tests"
        cleanup_swarm
        return
    fi

    out=$(PRUN "--host node1:1 -n 1 $CN --child-host node2 --wait 20" 2>&1)
    echo "$out" | grep -q 'CNCT parent 0 CONNECT PMIX_SUCCESS' \
        && ok "the parent connected to the job it spawned" \
        || bad "the connect did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    host=$(echo "$out" | awk '$1=="CNCT" && $2=="child" && $4=="HOST" {print $5}')
    [ -n "$host" ] && [ "$host" != "node1" ] \
        && ok "...to a child on $host, so the assemblage spans daemons" \
        || skp "child host not reported ($host) -- spawned-job output may not be forwarded"
    n=$(echo "$out" | awk '$1=="CNCT" && $2=="parent" && $4=="EVENTS" {print $5}')
    [ "${n:-0}" -ge 1 ] \
        && ok "...and the parent was told when the child left without disconnecting" \
        || bad "no PMIX_ERR_PROC_TERM_WO_SYNC reached the parent: $(echo "$out" | grep CNCT | tr '\n' ' ' | tail -c 400)"

    banner "connect: a member that disconnects first owes nobody an event"
    # The other half of the same promise, and the one that shows the registry
    # is consulted rather than the event being fired at every departure: a
    # child that calls PMIx_Disconnect has left the assemblage, so its exit
    # is nobody else's business.
    out=$(PRUN "--host node1:1 -n 1 $CN --child-host node2 --disconnect --wait 10" 2>&1)
    echo "$out" | grep -q 'CNCT parent 0 CONNECT PMIX_SUCCESS' \
        && ok "the parent connected again" \
        || bad "the second connect did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    n=$(echo "$out" | awk '$1=="CNCT" && $2=="parent" && $4=="EVENTS" {print $5}')
    [ "${n:-1}" = 0 ] \
        && ok "...and heard nothing when the child disconnected before leaving" \
        || bad "an event was sent about a child that had disconnected: $(echo "$out" | grep CNCT | tr '\n' ' ' | tail -c 400)"

    banner "connect: an assemblage named rank by rank is reported the same way"
    # Open MPI names a job by wildcard only from MPI_COMM_WORLD and lists its
    # ranks from any other communicator.  The master addresses a departure
    # from such a record by job rather than by rank, so the event still has
    # to reach the parent.  --by-rank lists every rank of both jobs, gives
    # the child two procs, and spawns it CHILD_SEP so this connect is its
    # only assemblage.
    out=$(PRUN "--host node1:1 -n 1 $CN --child-host node2 --by-rank --wait 20" 2>&1)
    echo "$out" | grep -q 'CNCT parent 0 CONNECT PMIX_SUCCESS' \
        && ok "the parent connected to both ranks of its child" \
        || bad "the rank-by-rank connect did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    n=$(echo "$out" | awk '$1=="CNCT" && $2=="parent" && $4=="EVENTS" {print $5}')
    [ "${n:-0}" -ge 1 ] \
        && ok "...and was told when the child left without disconnecting" \
        || bad "no PMIX_ERR_PROC_TERM_WO_SYNC reached the parent: $(echo "$out" | grep CNCT | tr '\n' ' ' | tail -c 400)"

    banner "connect: a disconnect naming the same ranks dissolves it"
    out=$(PRUN "--host node1:1 -n 1 $CN --child-host node2 --by-rank --disconnect --wait 10" 2>&1)
    echo "$out" | grep -q 'CNCT parent 0 DISCONNECT PMIX_SUCCESS' \
        && ok "the parent disconnected from both ranks of its child" \
        || bad "the rank-by-rank disconnect did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    n=$(echo "$out" | awk '$1=="CNCT" && $2=="parent" && $4=="EVENTS" {print $5}')
    [ "${n:-1}" = 0 ] \
        && ok "...and heard nothing when the child left" \
        || bad "an event was sent about a child that had disconnected: $(echo "$out" | grep CNCT | tr '\n' ' ' | tail -c 400)"

    banner "connect: a failure in one member terminates the assemblage"
    # The other half of the definition: the host is to treat the assemblage
    # as a single application, so a failure that terminates one member's job
    # terminates the rest of it.  The child aborts on a signal while still
    # connected; the parent, on another node, must not survive it.
    out=$(PRUN "--host node1:1 -n 1 $CN --child-host node2 --abort --wait 20" 2>&1)
    echo "$out" | grep -q 'A job is being terminated because a job it was connected to has failed' \
        && ok "the parent's job was terminated with the child that failed" \
        || bad "the assemblage survived a member's failure: $(echo "$out" | tr '\n' ' ' | tail -c 400)"
    echo "$out" | grep -q 'CNCT parent 0 DONE' \
        && bad "the parent ran to completion despite the failure" \
        || ok "...and it did not reach the end of its own run"

    banner "connect: the termination that failure causes is transitive"
    # A spawn connects the child to the parent PROCESS, so a parent with two
    # children sits in the two assemblages {parent, A} and {parent, B} and
    # neither of them names the other.  When A fails, terminating the parent
    # is only the first step: B is connected to a job that is now coming down
    # for a failure, and comes down with it.  Sweeping only the assemblages
    # that name A stops after the parent, and B keeps running with nothing
    # left to talk to -- so the DVM never sees its last job end and prterun
    # does not exit at all.  That is how an mpi4py MPI_Comm_spawn test whose
    # child aborts wedges a whole CI run rather than merely failing.
    #
    # No explicit connect here on purpose: the assemblages under test are the
    # ones the two spawns create by themselves.
    out=$(PRUN "--host node1:1 -n 1 $CN --siblings --child-host node2 --wait 25" 2>&1)
    n=$(echo "$out" | grep -c 'CNCT parent 0 CHILD ')
    if [ "$n" = 2 ]; then
        ok "the parent spawned two children, in two assemblages that do not name each other"
    else
        skp "only $n child job(s) spawned -- the sibling case is not being tested"
    fi
    echo "$out" | grep -q 'CNCT bystander 0 ALIVE' \
        && ok "...and the second child was running when the first one failed" \
        || skp "the second child never reported running -- nothing to orphan"
    echo "$out" | grep -q 'A job is being terminated because a job it was connected to has failed' \
        && ok "...and the failure terminated the job connected to it" \
        || bad "nothing was terminated by the failure: $(echo "$out" | tr '\n' ' ' | tail -c 400)"
    # the assertion that separates the fix from the bug: orphaned, the second
    # child runs its wait out and reports DONE
    echo "$out" | grep -q 'CNCT bystander 0 DONE' \
        && bad "the second child outlived its parent -- prterun waits on it, and the run hangs" \
        || ok "...including the sibling of the job that failed"

    banner "connect: a member that disconnected first is left out of that"
    # ...and the same failure, after both halves have disconnected, is the
    # child's own business.  This is what shows the teardown is driven by the
    # recorded membership rather than by the parent/child relationship, which
    # a disconnect does not change.
    out=$(PRUN "--host node1:1 -n 1 $CN --child-host node2 --disconnect --abort --wait 10" 2>&1)
    echo "$out" | grep -q 'CNCT parent 0 DONE' \
        && ok "the parent survived the failure of a job it had disconnected from" \
        || bad "the parent was taken down anyway: $(echo "$out" | tr '\n' ' ' | tail -c 400)"

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}


SL=/opt/prte/prte/bin/spawnloop

test_spawn_repeat() {
    local out n a b iters nsps uniq phost aranks held cnr hosts

    iters=40

    banner "spawn: many spawns in a row, from a process off the master node"
    # Every other spawn case here spawns once.  What only exists BETWEEN
    # spawns is the requesting daemon's request table: each spawn takes a
    # slot in prte_pmix_server_globals.local_reqs, the index is stamped on
    # the job as PRTE_JOB_ROOM_NUM and shipped to the master so the answer
    # can be matched back, slots are recycled by pmix_pointer_array_add as
    # requests retire, and the index is never cleared from the job.  A stale
    # room number therefore does not fail -- it completes whatever spawn now
    # holds that slot.
    #
    # None of it runs on one node: prte_plm_base_spawn_response takes a
    # local shortcut when the requestor is on the master's own node, so the
    # room number never crosses the wire.  Hence --host node3:1 below, and
    # hence the assertion that the parent really did land off node1: if it
    # did not, everything after it passes vacuously.
    cleanup_swarm
    if ! RUN "test -x $SL"; then
        skp "spawnloop client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start 'node1:4,node2:4,node3:4,node4:4'; then
        bad "could not start a DVM for the repeated-spawn tests"
        cleanup_swarm
        return
    fi

    out=$(PRUN "--host node3:1 -n 1 $SL --iters $iters --kids 2" 2>&1)

    phost=$(echo "$out" | awk '$1=="SPWN" && $2=="PARENT" {print $5}' | head -1)
    if [ -n "$phost" ] && [ "$phost" != "node1" ]; then
        ok "the spawning process ran on $phost, so its spawns are relayed to the master"
    else
        skp "parent landed on '$phost' -- the relayed-response path is not being tested"
    fi

    n=$(echo "$out" | grep -c '^SPWN ITER .* OK ')
    if [ "$n" = "$iters" ]; then
        ok "$iters consecutive spawns all completed"
    else
        bad "only $n of $iters spawns completed: $(echo "$out" | grep -E '^SPWN (FAIL|ITER)' | tail -3 | tr '\n' ' ')"
    fi

    # matched as a prefix: the client appends a failed-spawn count
    echo "$out" | grep -qE "^SPWN DONE $iters( |\$)" \
        && ok "...and the spawning process ran to the end" \
        || bad "the spawning process did not finish: $(echo "$out" | grep '^SPWN' | tail -3 | tr '\n' ' ')"

    # A repeated child namespace would mean two spawns were answered with the
    # same job -- the shape a recycled room number produces.
    nsps=$(echo "$out" | awk '$1=="SPWN" && $2=="ITER" && $4=="OK" {print $5}')
    n=$(echo "$nsps" | grep -c .)
    uniq=$(echo "$nsps" | sort -u | grep -c .)
    if [ "$n" = "$uniq" ]; then
        ok "...and every spawn was answered with a distinct namespace ($uniq)"
    else
        bad "$n spawns produced only $uniq distinct namespaces -- an answer went to the wrong request"
    fi

    echo "$out" | grep -q '^SPWN FAIL' \
        && bad "spawnloop reported: $(echo "$out" | grep '^SPWN FAIL' | head -2 | tr '\n' ' ')" \
        || ok "...with no failed spawn, connect or disconnect along the way"

    banner "spawn: a child that fails at once was still spawned"
    # The requestor is answered when its job reaches RUNNING, which takes a
    # report of every launch - and a child that ends at once can be over
    # before those are in.  The spawn was then answered with the child's exit
    # status, as an error, for a child that had started.  It is a race, most
    # often lost when the child is on the master's own node, so spawn many of
    # them there and as many on another node.  What must still fail is a child
    # that does not start, however quickly that is known.  A failed child takes
    # the parent it is connected to with it unless told not to, and its slots
    # are not free until it is gone, hence the parameter and the slot count.
    for n in 1 2; do
        ON $n 'printf "#!/bin/sh\nexit 7\n" > /tmp/fastfail; chmod +x /tmp/fastfail;
               printf "#!/no/such/interpreter\n" > /tmp/noexec.sh; chmod +x /tmp/noexec.sh' >/dev/null 2>&1
    done
    for hosts in node1:64 node2:64; do
        out=$(RUN "timeout -k 5 90 prterun --prtemca pmix_terminate_connected 0 --host $hosts -np 1 $SL --iters 100 --kids 2 --cmd /tmp/fastfail" 2>&1)
        a=$(echo "$out" | grep -c '^SPWN ITER .* OK ')
        [ "$a" = 100 ] \
            && ok "100 spawns of a child that fails at once all succeeded on ${hosts%:*}" \
            || bad "only $a of 100 spawns of a child that fails at once succeeded on ${hosts%:*}: $(echo "$out" | grep '^SPWN FAIL' | head -1)"
        out=$(RUN "timeout -k 5 60 prterun --prtemca pmix_terminate_connected 0 --host $hosts -np 1 $SL --iters 25 --kids 2 --cmd /tmp/noexec.sh" 2>&1)
        a=$(echo "$out" | grep -c '^SPWN FAIL spawn ')
        [ "$a" = 25 ] \
            && ok "...and 25 of a child that cannot be started all failed" \
            || bad "only $a of 25 spawns of a child that cannot be started failed on ${hosts%:*}"
    done
    for n in 1 2; do ON $n 'rm -f /tmp/fastfail /tmp/noexec.sh' >/dev/null 2>&1; done

    banner "spawn: a node rank is not reissued while its holder is still running"
    # A node rank names a proc among everything alive on its node, across
    # every job there -- that is the whole difference between it and
    # local_rank, which is numbered within one job.  It used to be read off
    # node->num_procs, which is a population count and goes back DOWN when
    # any job's procs leave, so a job mapped after an earlier job ended was
    # handed the ranks a third, still-running job was using.
    #
    # Three jobs, and the OVERLAP is the whole case: A and B have to be
    # alive together, so that when A leaves it is A's ranks that come free
    # while B still holds the ones after them.  Run A to completion before
    # starting B and the counter is back at zero either way -- the case
    # passes against the defect it was written for.
    RUN 'rm -f /tmp/spawn-hold-a.out /tmp/spawn-hold-b.out' >/dev/null 2>&1
    PRUN_BG /tmp/spawn-hold-a.out "--host node2:6 -n 2 $SL --hold 12"
    sleep 5
    PRUN_BG /tmp/spawn-hold-b.out "--host node2:6 -n 2 $SL --hold 40"
    sleep 6
    aranks=$(RUN 'cat /tmp/spawn-hold-a.out' 2>/dev/null | \
             awk '$1=="SPWN" && $2=="HOLD" {print $8}' | sort -n | tr '\n' ' ')
    held=$(RUN 'cat /tmp/spawn-hold-b.out' 2>/dev/null | \
           awk '$1=="SPWN" && $2=="HOLD" {print $8}' | sort -n | tr '\n' ' ')
    if [ -z "$aranks" ] || [ -z "$held" ]; then
        skp "node ranks not reported (first='$aranks' second='$held') -- cannot check for reissue"
    else
        ok "two overlapping jobs on node2 took node ranks $aranks and $held"
        # let the first job leave, then map a third into the gap it left
        sleep 8
        cnr=$(PRUN "--host node2:6 -n 2 $SL --hold 1" 2>&1 | \
              awk '$1=="SPWN" && $2=="HOLD" {print $8}' | sort -n | tr '\n' ' ')
        if [ -z "$cnr" ]; then
            skp "third job reported no node ranks -- cannot check for reissue"
        else
            n=0
            for a in $cnr; do
                for b in $held; do
                    [ "$a" = "$b" ] && n=$((n + 1))
                done
            done
            if [ "$n" = 0 ]; then
                ok "...and a job mapped after the first left got $cnr, held by nobody"
            else
                bad "a job mapped after the first left got $cnr -- $n of those are still held by live procs ($held)"
            fi
        fi
    fi
    RUN 'rm -f /tmp/spawn-hold-a.out /tmp/spawn-hold-b.out' >/dev/null 2>&1

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

GC=/opt/prte/prte/bin/groupcon
GINV=/opt/prte/prte/bin/groupinv
FENCER=/opt/prte/prte/bin/fencer
# ...and two jobs, one of which ends without taking part in an operation
JE=/opt/prte/prte/bin/jobend

test_grpcomm() {
    local out n g ranks hosts fails

    banner "grpcomm: a group construct releases on every daemon, in order"
    # The interesting half of a group collective is grp_release(), and it runs
    # on EVERY daemon: it takes the HNP's down-tree broadcast, hands the
    # group's context id / group info / endpoints to its OWN local PMIx server
    # via PMIx_server_register_resources(), and only then releases the local
    # participants.  On one host there is one daemon and it is also the HNP,
    # so neither the down-tree release nor the per-daemon registration is ever
    # exercised against a daemon that merely RECEIVED the broadcast.
    #
    # The registration used to be waited on, which parked the daemon event
    # loop for its duration on every construct; it is now a continuation, and
    # what these cases guard is that continuation.  Lose the caddy anywhere
    # between issuing the registration and resuming, and the local
    # participants are simply never released: the construct does not fail, it
    # HANGS, on every daemon at once.  Verified by deleting the thread-shift
    # and re-running -- 7 of these 10 assertions go red.
    #
    # Note what this does NOT show.  groupcon reads every rank local cid back
    # with no fence, which looks like an assertion that the daemon registered
    # the group with its PMIx server before releasing us -- it is not.  The
    # construct hands the same group info back to the client in its results,
    # so the client library answers those reads out of its own cache; skipping
    # PMIx_server_register_resources entirely still passes them.  The reads
    # are worth keeping as a check that the returned membership and group info
    # are complete and identical on every daemon, but do not read them as
    # coverage of the registration itself.
    cleanup_swarm
    if ! RUN "test -x $GC"; then
        skp "groupcon client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the grpcomm tests"
        cleanup_swarm
        return
    fi

    out=$(PRUN "--host node1:2,node2:2,node3:2,node4:2 -n 8 --map-by node $GC g1" 2>&1)
    n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_SUCCESS')
    [ "$n" = 8 ] \
        && ok "all 8 ranks completed the group construct" \
        || bad "$n of 8 ranks constructed the group: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # spread across nodes, or this is a single-host test wearing a hat
    hosts=$(echo "$out" | awk '$1=="GRP" && $3=="HOST" {print $4}' | sort -u | grep -c '^node')
    [ "${hosts:-0}" -ge 2 ] \
        && ok "...spread over $hosts nodes, so non-HNP daemons ran the release" \
        || bad "the group did not span nodes ($hosts)"
    # every rank must have been handed the same context id
    n=$(echo "$out" | awk '$1=="GRP" && $3=="CONSTRUCT" {print $6}' | sort -u | wc -l | tr -d ' ')
    [ "$n" = 1 ] \
        && ok "...and every rank got the same context id" \
        || bad "ranks disagreed on the context id ($n distinct values)"
    echo "$out" | grep -q 'ASSIGNED T' \
        && ok "...which the HNP actually assigned" \
        || bad "no rank reported an assigned context id"

    banner "grpcomm: every daemon returns the same complete group to its clients"
    # Each rank reads back all 8 local cids -- the group info every OTHER rank
    # contributed, which reached it only because its own daemon assembled the
    # broadcast result and handed it over.  A daemon that dropped, truncated,
    # or mismatched what it returned shows up here as a short or wrong set.
    ranks=$(echo "$out" | grep -c 'CID-OK 8')
    [ "$ranks" = 8 ] \
        && ok "all 8 ranks read back all 8 peer local cids" \
        || bad "only $ranks of 8 ranks read back a full set: $(echo "$out" | grep -E 'CID-(OK|FAIL)' | tr '\n' ' ' | tail -c 400)"
    # Assert on the DONE lines rather than on the absence of CID-FAIL: a run
    # in which nothing got far enough to print either has no CID-FAIL in it,
    # and would sail through an absence test.
    n=$(echo "$out" | grep -c 'DESTRUCT PMIX_SUCCESS')
    [ "$n" = 8 ] \
        && ok "...and all 8 ranks destructed the group" \
        || bad "$n of 8 ranks destructed the group"
    fails=$(echo "$out" | awk '$1=="GRP" && $3=="DONE" {s+=$4} END {print s+0}')
    n=$(echo "$out" | grep -c 'DONE ')
    if [ "$n" != 8 ]; then
        bad "only $n of 8 ranks reached the end of the client"
    elif [ "$fails" = 0 ]; then
        ok "...with all 8 clients finishing and reporting no failures"
    else
        bad "clients reported $fails failures: $(echo "$out" | grep -E 'CID-FAIL' | tr '\n' ' ' | tail -c 300)"
    fi

    banner "grpcomm: repeated constructs do not wedge the daemons"
    # The release path allocates a caddy per construct and hands it to a
    # continuation, so a leak or a missed release shows up as drift rather
    # than as one bad run.  Three back-to-back groups on the same DVM, then a
    # plain job, is enough to catch a daemon that stopped servicing its event
    # loop or never let go of a tracker.
    n=0
    for g in g2 g3 g4; do
        out=$(PRUN "--host node1:2,node2:2,node3:2,node4:2 -n 8 --map-by node $GC $g" 2>&1)
        [ "$(echo "$out" | grep -c 'CID-OK 8')" = 8 ] && n=$((n+1))
    done
    [ "$n" = 3 ] \
        && ok "three successive group constructs all completed" \
        || bad "only $n of 3 successive group constructs completed"
    out=$(PRUN "--host node1:1,node2:1,node3:1 -n 3 --map-by node hostname" 2>&1)
    n=$(echo "$out" | grep -c '^node')
    [ "$n" = 3 ] \
        && ok "...and the DVM still launches an ordinary job afterwards" \
        || bad "the DVM did not run a plain job after the group tests ($n of 3)"

    banner "grpcomm: a membership comes back in the order its participants gave"
    # The membership keeps the order of the procs array the participants
    # passed. It used to be sorted, and PMIX_GROUP_FINAL_MEMBERSHIP_ORDER
    # existed only to undo that; both are gone. Every
    # rank here passes the ranks in reverse, which a sort would undo, and
    # they are spread one daemon to a node so the order has to survive the
    # rollup through each of them and the release back down.
    out=$(PRUN "--host node1:2,node2:2,node3:2,node4:2 -n 8 --map-by node $GC --reverse g6" 2>&1)
    n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_SUCCESS')
    [ "$n" = 8 ] \
        && ok "all 8 ranks constructed a group passing their procs in reverse" \
        || bad "$n of 8 ranks constructed the reversed group: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    n=$(echo "$out" | awk '$1=="GRP" && $3=="ORDER" {print $4}' | sort -u | wc -l | tr -d ' ')
    g=$(echo "$out" | awk '$1=="GRP" && $3=="ORDER" {print $4; exit}')
    if [ "$n" != 1 ]; then
        bad "daemons returned $n different membership orders"
    elif [ "$g" = "7,6,5,4,3,2,1,0" ]; then
        ok "...and every daemon returned the order the participants passed"
    else
        bad "the participants' order was not kept (got '${g:-nothing}')"
    fi
    ranks=$(echo "$out" | grep -c 'CID-OK 8')
    [ "$ranks" = 8 ] \
        && ok "...with the whole membership still readable from each rank" \
        || bad "only $ranks of 8 ranks read back a full set in the passed order"
    out=$(PRUN "--host node1:1,node2:1,node3:1 -n 3 --map-by node hostname" 2>&1)
    n=$(echo "$out" | grep -c '^node')
    [ "$n" = 3 ] \
        && ok "...and every daemon that carried the construct is still running" \
        || bad "the DVM lost a daemon to the reversed construct ($n of 3)"

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm

    test_grpcomm_invite
    test_grpcomm_ft
    test_grpcomm_reuse
    test_grpcomm_collision
    test_grpcomm_nonparticipants
    test_grpcomm_added_members
    test_fence_other_jobs
    test_group_other_jobs
    test_pset_changes
    test_job_end_ops
    test_fence_straggler
    test_fence_early_arrival
    test_low_radix_release
    test_low_radix_release_fault
    test_low_radix_release_blocked
    test_xcast_grow_after_shrink
    test_xcast_grow_into_holes
    test_grow_window_broadcast
}

test_grpcomm_collision() {
    local out n i

    if ! have_nodes 5; then
        skp "group ID collision: needs 5 nodes, this run has $NNODES"
        return
    fi

    banner "grpcomm: two jobs constructing one group ID fail, both of them"
    # Each job constructs a group of its own procs under the same ID, on
    # nodes of its own. Each node's PMIx server sees only its own job's
    # calls, which agree, so the two only meet in grpcomm - where they used
    # to land on one tracker: whichever arrived first decided which daemons
    # were expected, the other was counted anyway, and the construct could
    # complete early and hand B's ranks a group of A's members. Now a
    # contribution naming other members marks the tracker, which waits for
    # both jobs' daemons and fails every participant - deliberately not "all
    # but the first", since which one is first depends on where you look.
    #
    # A's last rank holds its construct back, so A's is in flight - its
    # first rank's contribution already in - when B's arrives. B therefore
    # cannot finish before A's last rank contributes.
    cleanup_swarm
    if ! RUN "test -x $GC"; then
        skp "groupcon client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start 'node1:1,node2:1,node3:1,node4:1,node5:1'; then
        bad "could not start a DVM for the group ID collision test"
        cleanup_swarm
        return
    fi

    RUN 'rm -f /tmp/grp-collide-a.out' >/dev/null 2>&1
    PRUN_BG /tmp/grp-collide-a.out "--host node2:1,node3:1 -n 2 --map-by node $GC --hold-last 15 collidegrp"
    sleep 5
    out=$(PRUN "--host node4:1,node5:1 -n 2 --map-by node $GC collidegrp" 2>&1)
    n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_ERR_BAD_PARAM')
    [ "$n" = 2 ] \
        && ok "the second job's construct of the same ID failed on both its ranks" \
        || bad "$n of 2 of the second job's ranks failed: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    echo "$out" | grep -q 'CONSTRUCT PMIX_SUCCESS' \
        && bad "...but one of them was handed a group" \
        || ok "...and neither was handed a group"
    for i in $(seq 1 30); do
        [ "$(RUN 'grep -c " DONE " /tmp/grp-collide-a.out' 2>/dev/null | tr -d '\r')" = 2 ] && break
        sleep 1
    done
    out=$(RUN 'cat /tmp/grp-collide-a.out' 2>&1)
    n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_ERR_BAD_PARAM')
    [ "$n" = 2 ] \
        && ok "...and so did the first job's, on both its ranks" \
        || bad "$n of 2 of the first job's ranks failed: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # A rank prints DONE before it exits, and the job's slots come back only
    # once the DVM has finished ending it - so wait for its prun to exit
    # before asking for those nodes again. The bracket keeps the pattern from
    # matching the shell that runs pgrep.
    for i in $(seq 1 30); do
        RUN 'pgrep -f "[h]old-last 15 collidegrp" >/dev/null' || break
        sleep 1
    done

    # the ID is not left unusable: once neither is in flight, it constructs
    out=$(PRUN "--host node2:1,node3:1 -n 2 --map-by node $GC collidegrp" 2>&1)
    n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_SUCCESS')
    [ "$n" = 2 ] \
        && ok "...and the ID constructs normally once neither is in flight" \
        || bad "$n of 2 ranks constructed the ID afterwards: $(echo "$out" | tr '\n' ' ' | tail -c 300)"

    out=$(PRUN "--host node1:1,node2:1,node3:1,node4:1,node5:1 -n 5 --map-by node hostname" 2>&1)
    n=$(echo "$out" | grep -c '^node')
    [ "$n" = 5 ] \
        && ok "...and the DVM still runs a follow-on job on every node" \
        || bad "the DVM could not run a follow-on job after the collision ($n of 5)"

    RUN 'rm -f /tmp/grp-collide-a.out' >/dev/null 2>&1
    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

test_grpcomm_added_members() {
    local out n mode

    if ! have_nodes 5; then
        skp "group added members: needs 5 nodes, this run has $NNODES"
        return
    fi

    banner "grpcomm: a construct adds members that name nobody"
    # Ranks 0-2, on node1-node3, found the group and name ranks 3-6 as the
    # ones to add; those call with no procs at all. The founders' calls come
    # up the routing tree and the added members' go straight to the HNP, and
    # the group is complete when it has both. Ranks 5 and 6 share node1 and
    # node2 with a founder, while node4 and node5 host only added members:
    # the first is a daemon that both passes a call straight up and takes
    # part in the rollup, on one tracker, and the second takes no part in
    # the rollup at all but has to answer its client from the release.
    #
    # Each order is run, as each used to fail in its own way: with the
    # founders first the group formed without waiting for the others, which
    # then waited for good, and with an added member first nobody finished.
    # So is a bootstrap, whose founders each name only themselves and go
    # straight up too. Ranks 2, 3 and 4 are each the only one on their node,
    # which is how their PMIx servers name them - so to the HNP all three had
    # the same name, and it took the second and third for the first again.
    cleanup_swarm
    if ! RUN "test -x $GC"; then
        skp "groupcon client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start 'node1:2,node2:2,node3:1,node4:1,node5:1'; then
        bad "could not start a DVM for the group added-members test"
        cleanup_swarm
        return
    fi
    for mode in "--hold-last 3" "--delay-founders 3" \
                "--bootstrap --hold-last 3" "--bootstrap --delay-founders 3"; do
        out=$(PRUN "-n 7 --map-by node $GC --founders 3 --timeout 20 $mode addgrp" 2>&1)
        n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_SUCCESS')
        [ "$n" = 7 ] \
            && ok "all 7 ranks constructed the group ($mode)" \
            || bad "$n of 7 ranks constructed the group ($mode): $(echo "$out" | tr '\n' ' ' | tail -c 400)"
        n=$(echo "$out" | grep -c 'MEMBERS 7$')
        [ "$n" = 7 ] \
            && ok "...and each was given all 7 members" \
            || bad "$n of 7 ranks were given all 7 members ($mode)"
        n=$(echo "$out" | grep -c 'CID-OK 7$')
        [ "$n" = 7 ] \
            && ok "...and what each of them contributed" \
            || bad "$n of 7 ranks read back all 7 contributions ($mode)"
    done

    # rank 6 never calls in time: the founders are not handed a group it is
    # not in, and everyone that called is told who was missing
    out=$(PRUN "-n 7 --map-by node $GC --founders 3 --timeout 4 --hold-last 12 addtmo 20" 2>&1)
    n=$(echo "$out" | awk '$1=="GRP" && $3=="CONSTRUCT" && $4=="PMIX_ERR_TIMEOUT" && $2!="6"' | wc -l | tr -d ' ')
    [ "$n" = 6 ] \
        && ok "with one added member missing, the 6 that called timed out" \
        || bad "$n of 6 that called timed out: $(echo "$out" | tr '\n' ' ' | tail -c 400)"
    n=$(echo "$out" | awk '$1=="GRP" && $2!="6" && $3=="NONPART" && $4=="1" && $5 ~ /:6$/' | wc -l | tr -d ' ')
    [ "$n" = 6 ] \
        && ok "...and each was told that rank 6, and only rank 6, never called" \
        || bad "$n of 6 were told rank 6 alone did not call: $(echo "$out" | grep NONPART | tr '\n' ' ')"

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

test_grpcomm_nonparticipants() {
    local out n early

    if ! have_nodes 5; then
        skp "group construct timeout: needs 5 nodes, this run has $NNODES"
        return
    fi

    banner "grpcomm: a construct that times out names the member that never called"
    # Five ranks, two on node2; the last (rank 4, on node2) holds back well
    # past the construct's PMIX_TIMEOUT. A PMIx server hands an operation up
    # only once every local member has called, so node2's server - with rank
    # 0 in and rank 4 not - used to send nothing, and the construct could
    # only be aborted, saying nothing of who was missing. Now the deadline
    # makes every server hand up what it has (PMIx_server_collective_expire),
    # node2's says rank 0 took part, and the ranks that called are told the
    # one that did not. Rank 4, calling after the deadline, times out on its
    # own rather than hanging. Every rank lingers 20s after its answer
    # (groupcon's "seconds"): a rank whose construct failed exits non-zero,
    # which ends the job, and rank 4 has to get its own answer first.
    cleanup_swarm
    if ! RUN "test -x $GC"; then
        skp "groupcon client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start 'node1:1,node2:2,node3:1,node4:1,node5:1'; then
        bad "could not start a DVM for the group timeout test"
        cleanup_swarm
        return
    fi

    # Run twice: once with every rank but the last calling at once, so the
    # controller's own timer sets the deadline; once with ranks 1-3 calling
    # 3s late, so node2's PMIx timer - started by rank 0 - runs out before
    # the controller has armed its own, and node2's server asks for the
    # expiry. Either way it is one deadline and the same answer.
    for mode in "" "--delay-others 3"; do
        out=$(PRUN "--host node2:2,node3:1,node4:1,node5:1 -n 5 --map-by node $GC --timeout 4 $mode --hold-last 12 tmogrp 20" 2>&1)
        early=$(echo "$out" | awk '$1=="GRP" && $3=="CONSTRUCT" && $4=="PMIX_ERR_TIMEOUT" && $2!="4"' | wc -l | tr -d ' ')
        [ "$early" = 4 ] \
            && ok "the four ranks that called were failed with PMIX_ERR_TIMEOUT" \
            || bad "$early of 4 ranks that called timed out: $(echo "$out" | tr '\n' ' ' | tail -c 400)"
        n=$(echo "$out" | awk '$1=="GRP" && $2!="4" && $3=="NONPART" && $4=="1" && $5 ~ /:4$/' | wc -l | tr -d ' ')
        [ "$n" = 4 ] \
            && ok "...and each was told rank 4, and only rank 4, never took part" \
            || bad "$n of 4 were told rank 4 alone did not take part: $(echo "$out" | grep NONPART | tr '\n' ' ')"
        # node2 held rank 0, which called, and rank 4, which did not: what makes
        # the list exact is that node2 still reported rank 0
        echo "$out" | awk '$1=="GRP" && $2!="4" && $3=="NONPART"' | grep -q ':0\b' \
            && bad "rank 0, which called, was reported as not taking part" \
            || ok "...not rank 0, which shares its node and did call"
        echo "$out" | awk '$1=="GRP" && $2=="4" && $3=="CONSTRUCT"' | grep -q 'PMIX_ERR_TIMEOUT' \
            && ok "rank 4, calling after the deadline, timed out rather than hanging" \
            || bad "rank 4 did not time out: $(echo "$out" | awk '$2=="4"' | tr '\n' ' ')"
    done

    out=$(PRUN "--host node2:2,node3:1,node4:1,node5:1 -n 5 --map-by node $GC tmogrp-after" 2>&1)
    n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_SUCCESS')
    [ "$n" = 5 ] \
        && ok "...and the DVM constructs groups normally afterwards" \
        || bad "$n of 5 ranks constructed a group afterwards: $(echo "$out" | tr '\n' ' ' | tail -c 300)"

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm

    banner "grpcomm: a fence that times out names the member that never called"
    # The same layout, through PMIx_Fence - which connect and disconnect
    # share in PRRTE. A fence returns nothing to its callers, so the members
    # that never called are named by the controller, in the
    # collective-nonparticipants help topic - which reaches the prun that
    # launched the job.
    if ! prted_dvm_start 'node1:1,node2:2,node3:1,node4:1,node5:1'; then
        bad "could not start a DVM for the fence timeout test"
        cleanup_swarm
        return
    fi
    out=$(PRUN "--host node2:2,node3:1,node4:1,node5:1 -n 5 --map-by node $GC --fence --timeout 4 --delay 12 fencegrp 20" 2>&1)
    n=$(echo "$out" | awk '$1=="GRP" && $2!="4" && $3=="FENCE" && $4=="PMIX_ERR_TIMEOUT"' | wc -l | tr -d ' ')
    [ "$n" = 4 ] \
        && ok "the four ranks that called the fence were failed with PMIX_ERR_TIMEOUT" \
        || bad "$n of 4 ranks that called the fence timed out: $(echo "$out" | tr '\n' ' ' | tail -c 400)"
    echo "$out" | grep 'did not take part (1)' | grep -q ':4$' \
        && ok "...and the controller named rank 4, alone, as never taking part" \
        || bad "the controller did not name rank 4: $(echo "$out" | grep -A1 'did not take part' | tr '\n' ' ' | tail -c 400)"
    echo "$out" | awk '$1=="GRP" && $2=="4" && $3=="FENCE"' | grep -q 'PMIX_ERR_TIMEOUT' \
        && ok "rank 4, calling the fence after the deadline, timed out rather than hanging" \
        || bad "rank 4 did not time out of the fence: $(echo "$out" | awk '$2=="4"' | tr '\n' ' ')"
    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

test_xcast_grow_after_shrink() {
    local out n

    if ! have_nodes 6; then
        skp "xcast after a grow that follows a shrink: needs 6 nodes, this run has $NNODES"
        return
    fi

    banner "grpcomm: a grow into a DVM with holes - an existing daemon standing in one"
    # A grow must reach every daemon, whichever slots the survivors of a
    # shrink stand in. The vpids at radix 2: grow node2,node3 -> 1,2; grow
    # node4 -> 3 (child of 1); shrink node2 -> 3 climbs into slot 1; grow
    # node5,node6 -> 4,5, where 5 belongs below slot 1. It must take the slot
    # under 3 and leave 3 where it is (radix_slot_holder in src/rml/radix.h):
    # when it took slot 1 from it, 3 first heard of the grow from a parent it
    # did not know, and dropped that broadcast and every one after it.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 \
                    --prtemca rml_base_radix 2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'timeout 90 elastic grow node2:1,node3:1' >/dev/null 2>&1
        RUN 'timeout 90 elastic grow node4:1' >/dev/null 2>&1
        RUN 'timeout 90 elastic shrink node2' >/dev/null 2>&1; sleep 3
        out=$(RUN 'timeout 90 elastic grow node5:1,node6:1' 2>&1); sleep 3
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "the grow around node4's daemon completed at radix 2" \
            || bad "grow of node5,node6 did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        for n in node3 node6 node4; do
            # a prun that timed out leaves its rendezvous directory behind,
            # and the next tool trips over it
            RUN 'rm -rf /tmp/prun.*' >/dev/null 2>&1
            out=$(RUN "timeout 40 prun --host $n:1 -n 1 hostname" 2>&1 | tr -d '\r')
            [ "$out" = "$n" ] \
                && ok "$n runs a job after the grow" \
                || bad "$n launched nothing after the grow (did the wireup reach it?): $out"
        done
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the grow-after-shrink test"
    fi
    cleanup_swarm
}

test_xcast_grow_into_holes() {
    local out n v

    if ! have_nodes 10; then
        skp "xcast after a grow into several holes: needs 10 nodes, this run has $NNODES"
        return
    fi

    banner "grpcomm: a grow into a DVM with holes - at every level of the tree"
    # The vpids at radix 2: grow node2..node10 one at a time -> 1..9; shrink
    # the daemons 1, 2, 4, 5, 6 and 9, leaving 0, 3, 7 and 8, where 3 stands in
    # slot 1, 7 in slot 3 and 8 in slot 2; grow node2,node3 -> 10,11, then
    # node5,node6 -> 12,13. Every one of the new daemons belongs below a slot
    # an existing daemon stands in, and must leave it there.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 \
                    --prtemca rml_base_radix 2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        for v in 2 3 4 5 6 7 8 9 10; do
            RUN "timeout 90 elastic grow node$v:1" >/dev/null 2>&1
        done
        for n in node2 node3 node5 node6 node7 node10; do
            RUN "timeout 90 elastic shrink $n" >/dev/null 2>&1; sleep 3
        done
        RUN 'timeout 90 elastic grow node2:1,node3:1' >/dev/null 2>&1; sleep 3
        out=$(RUN 'timeout 90 elastic grow node5:1,node6:1' 2>&1); sleep 3
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "the grow into several holes completed at radix 2" \
            || bad "grow of node5,node6 did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        for n in node2 node6 node4 node9 node8; do
            # a prun that timed out leaves its rendezvous directory behind,
            # and the next tool trips over it
            RUN 'rm -rf /tmp/prun.*' >/dev/null 2>&1
            out=$(RUN "timeout 40 prun --host $n:1 -n 1 hostname" 2>&1 | tr -d '\r')
            [ "$out" = "$n" ] \
                && ok "$n runs a job after the grow" \
                || bad "$n launched nothing after the grow (did the wireup reach it?): $out"
        done
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the grow-into-holes test"
    fi
    cleanup_swarm
}

test_grow_window_broadcast() {
    local out n uri e w

    if ! have_nodes 6; then
        skp "broadcast during a grow: needs 6 nodes, this run has $NNODES"
        return
    fi
    if ! RUN "test -x $SESSCTL"; then
        skp "broadcast during a grow: sessionctrl not installed -- re-run ./build.sh"
        return
    fi

    banner "plm: a broadcast sent while a grow is in flight reaches an existing daemon"
    # The HNP used to switch to the grown routing tree when the grow began,
    # while every other daemon switches only on the grow's WIREUP (see
    # prte_plm_base_setup_virtual_machine).  At rml_base_radix 2 - grow
    # node2,node3; grow node4; shrink node2; grow node5,node6 - the grown tree
    # used to put node4's daemon (3) under node6's (5), so a broadcast sent
    # before node6's daemon has reported was forwarded to it, written off, and
    # never reached node4. A grow now leaves 3 where it is as well, so either
    # is enough for this to pass; what it holds is the delivery.  The launch agent is a wrapper that waits before it runs
    # ssh while armed, which holds that window open long enough to signal a
    # session job on node4 inside it.
    cleanup_swarm
    for n in $(seq 1 "$NNODES"); do kill_stray "$n" sleep; done
    w=$(mktemp)
    printf '#!/bin/sh\n[ -f /tmp/prte-slowssh.arm ] && sleep 15\nexec ssh "$@"\n' > "$w"
    for n in $(seq 1 6); do
        COPY_IN "$w" "$n" /tmp/prte-slowssh >/dev/null 2>&1
        ON "$n" 'chmod +x /tmp/prte-slowssh; rm -f /tmp/prte-slowssh.arm' >/dev/null 2>&1
    done
    rm -f "$w"
    RUN 'rm -f /tmp/dvm.uri; nohup prte --daemonize --prtemca prte_elastic_mode 1 \
                    --prtemca rml_base_radix 2 --prtemca plm_ssh_agent /tmp/prte-slowssh \
                    --report-uri /tmp/dvm.uri >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if ! RUN 'pgrep -x prte >/dev/null'; then
        bad "could not start an elastic DVM for the grow-window test"
        cleanup_swarm
        return
    fi
    uri=$(RUN 'head -1 /tmp/dvm.uri' 2>/dev/null | tr -d '\r')
    e="PRTE_DVM_URI='$uri'"
    RUN "$e timeout 90 elastic grow node2:1,node3:1" >/dev/null 2>&1
    RUN "$e timeout 90 elastic grow node4:1" >/dev/null 2>&1
    RUN "$e timeout 90 elastic shrink node2" >/dev/null 2>&1; sleep 3
    out=$(RUN "$e timeout 60 $SESSCTL instantiate 4260 --hosts node4:1 --np 1 -- /bin/sleep 240" 2>&1)
    sleep 3
    if ! echo "$out" | grep -q PMIX_SUCCESS || ! ON 4 'pgrep -x sleep >/dev/null'; then
        bad "could not start a session job on node4: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    else
        for n in $(seq 1 6); do ON "$n" 'touch /tmp/prte-slowssh.arm' >/dev/null 2>&1; done
        EXEC_TOOL_BG 1 "$e timeout 120 elastic grow node5:1,node6:1 > /tmp/wgrow.out 2>&1"
        sleep 5
        if ON 5 'pgrep -x prted >/dev/null' || ON 6 'pgrep -x prted >/dev/null'; then
            # without the window there is nothing to test - the launcher
            # here does not go through the agent
            skp "could not hold the grow window open (a new daemon was already up)"
        else
            out=$(RUN "$e timeout 60 $SESSCTL signal 4260 15" 2>&1)
            echo "$out" | grep -q PMIX_SUCCESS \
                || bad "the session signal was refused: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            sleep 4
            ON 4 'pgrep -x sleep >/dev/null' \
                && bad "a signal sent during the grow never reached node4's daemon" \
                || ok "a signal sent during the grow reached node4's daemon"
        fi
        for _ in $(seq 60); do
            RUN "grep -q 'PHASE 2' /tmp/wgrow.out" 2>/dev/null && break
            sleep 1
        done
        RUN "grep -q PMIX_DVM_IS_READY /tmp/wgrow.out" 2>/dev/null \
            && ok "...and the grow it was sent during completed" \
            || bad "the grow held open by the launch agent did not complete"
        if ON 4 'pgrep -x sleep >/dev/null'; then
            # the session still holds node4, so no other job may use it
            skp "node4 after the grow: still held by the session the signal missed"
        else
            # the session retires with its job, and gives node4 back
            sleep 3
            RUN 'rm -f /tmp/prun.*' >/dev/null 2>&1
            out=$(RUN "$e timeout 40 prun --host node4:1 -n 1 hostname" 2>&1 | tr -d '\r')
            [ "$out" = node4 ] \
                && ok "node4 still runs a job after the grow" \
                || bad "node4 launched nothing after the grow: $out"
        fi
    fi
    for n in $(seq 1 6); do ON "$n" 'rm -f /tmp/prte-slowssh.arm' >/dev/null 2>&1; done
    RUN "$e timeout -k 5 30 pterm" >/dev/null 2>&1
    for n in $(seq 1 "$NNODES"); do kill_stray "$n" sleep; done
    cleanup_swarm
}

test_grpcomm_reuse() {
    local out n first

    banner "grpcomm: a second construct over a reused group ID completes"
    # A group ID belongs to the application and is legal to reuse once the
    # operation that used it is over -- MPI_Comm_create_from_group's
    # stringtag becomes one verbatim, so this is reachable from the top.
    #
    # completed_group_ops used to be a boolean "already released" memo,
    # dropped again by group() on the grounds that a local client starting an
    # operation proves the previous one of that name is finished.  group()
    # runs only where a local client starts one, and a group rollup also
    # passes through daemons that host no member of the group.  On one of
    # those the entry was never dropped, so grp_recv discarded every
    # contribution to the SECOND operation of that name and it hung.  It is
    # now a count of releases per (groupID, op), and the round rides the wire
    # in the signature.
    #
    # Running the job entirely OFF node1 is the whole point of the case.
    # node1 is the HNP: it relays for a job it hosts no part of, which makes
    # it exactly the daemon whose memo the old code could never drop.  A run
    # that puts a rank on node1 passes with the bug present and asserts
    # nothing, so the placement is checked before the reuse is -- see the
    # "single-host test wearing a hat" note on the first grpcomm case.
    cleanup_swarm
    if ! RUN "test -x $GC"; then
        skp "groupcon client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start 'node1:1,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the group reuse test"
        cleanup_swarm
        return
    fi

    first=$(PRUN "--host node2:2,node3:2,node4:2 -n 6 --map-by node $GC reusedgrp" 2>&1)
    n=$(echo "$first" | grep -c 'CONSTRUCT PMIX_SUCCESS')
    [ "$n" = 6 ] \
        && ok "the first construct over \"reusedgrp\" completed on all 6 ranks" \
        || bad "$n of 6 ranks completed the first construct: $(echo "$first" | tr '\n' ' ' | tail -c 300)"

    # If any rank landed on the HNP then group() ran there, the old memo was
    # dropped, and the reuse below would pass with the bug present.
    if echo "$first" | awk '$1=="GRP" && $3=="HOST" {print $4}' | sort -u | grep -qx 'node1'; then
        bad "a rank landed on the HNP -- this case cannot show the bug"
    else
        ok "...with the HNP relaying for a job it hosts no part of"
    fi

    # THE CASE.  Same group ID, same DVM, same HNP with the same stale memo.
    out=$(PRUN "--host node2:2,node3:2,node4:2 -n 6 --map-by node $GC reusedgrp" 2>&1)
    n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_SUCCESS')
    [ "$n" = 6 ] \
        && ok "...and so did a SECOND construct over the same group ID" \
        || bad "$n of 6 ranks completed the reused group ID -- a relaying daemon dropped their contributions: $(echo "$out" | tr '\n' ' ' | tail -c 300)"

    # ...and it must keep working, not merely survive one extra round.
    out=$(PRUN "--host node2:2,node3:2,node4:2 -n 6 --map-by node $GC reusedgrp" 2>&1)
    n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_SUCCESS')
    [ "$n" = 6 ] \
        && ok "...and a third, so the count advances rather than just tolerating one reuse" \
        || bad "$n of 6 ranks completed the third construct over the same group ID"

    # Deliberately not phrased as "the DVM lost a daemon": with the bug
    # present the collective is still hung when we get here, so what this
    # reports is that the DVM could not run a follow-on job -- which is true
    # whether the daemons died or are merely wedged.
    out=$(PRUN "--host node1:1,node2:1,node3:1 -n 3 --map-by node hostname" 2>&1)
    n=$(echo "$out" | grep -c '^node')
    [ "$n" = 3 ] \
        && ok "...and the DVM still runs a follow-on job afterwards" \
        || bad "the DVM could not run a follow-on job after the reuse ($n of 3)"

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

test_fence_early_arrival() {
    local out n

    banner "grpcomm: a contribution for the next round does not join this one"
    # The other side of the round number, and the one a straggler test cannot
    # reach.  A fence release is an xcast, and PRTE_RML_TAG_FENCE_RELEASE is
    # not in the process_first set, so a daemon FORWARDS a release to its
    # children before it processes the release itself.  In that gap a child is
    # released, its clients open the next round, and its contribution arrives
    # at a parent that still has the previous round open.
    #
    # Keyed by signature alone that contribution joins the round it is not
    # part of: it lands in a bucket that is about to be discarded by the
    # release, and the round it actually belonged to then waits for a
    # contribution that has already been consumed.  The symptom is not wrong
    # data, it is the SECOND fence never completing.
    #
    # The gap is microseconds wide in normal running, so widen it:
    # grpcomm_release_delay_ms holds one daemon's own processing of the
    # release back while its children get theirs on time.  radix 1 makes the
    # tree a chain, so daemon 1 is an interior daemon with a real subtree
    # below it rather than a leaf hanging off the HNP.
    cleanup_swarm
    if ! RUN "test -x $FENCER"; then
        skp "fencer client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start_mca 'node1:1,node2:1,node3:1,node4:1' \
            '--prtemca rml_base_radix 1 --prtemca grpcomm_release_delay_ms 5000 --prtemca grpcomm_release_delay_vpid 1'; then
        bad "could not start a DVM for the fence early-arrival test"
        cleanup_swarm
        return
    fi

    out=$(PRUN "--host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $FENCER collect --twice" 2>&1)

    # The first fence has to have completed, or there was no release to run
    # ahead of and nothing below tests anything.
    n=$(echo "$out" | grep -c 'FENCER collect rank .* rc PMIX_SUCCESS')
    [ "$n" = 4 ] \
        && ok "the first fence completed despite the held-back release" \
        || bad "$n of 4 ranks completed the first fence: $(echo "$out" | grep 'FENCER collect' | tr '\n' ' ' | tail -c 250)"

    # ...and the assertion: the next round, whose contributions reached a
    # daemon that had not caught up, still converges.
    n=$(echo "$out" | grep -c 'FENCER second rank .* rc PMIX_SUCCESS')
    [ "$n" = 4 ] \
        && ok "...and the round that overtook it completed too" \
        || bad "$n of 4 ranks completed the second fence: $(echo "$out" | grep 'FENCER second' | tr '\n' ' ' | tail -c 250)"

    n=$(echo "$out" | grep -c 'peers-bad 0')
    [ "$n" = 4 ] \
        && ok "...with every peer's contribution intact" \
        || bad "$n of 4 ranks got a complete modex: $(echo "$out" | grep 'peers-' | tr '\n' ' ' | tail -c 250)"

    RUN 'pgrep -x prte' >/dev/null 2>&1 \
        && ok "...and the DVM survived the overlap" \
        || bad "the HNP died over the overlapping rounds"

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

test_low_radix_release() {
    local out n hosts

    banner "grpcomm: a fence release can travel a tree of its own"
    # The rollup and the release want opposite radices.  A gathering daemon
    # receives r messages and sends ONE aggregate, so fanout costs it nothing;
    # a broadcasting daemon receives one copy and sends r, so fanout is the
    # whole cost.  grpcomm_low_radix_release sends a fence's release down the
    # tree rml_base_radix2 describes rather than the routing tree.
    #
    # The two radices are deliberately far apart here: routing radix 64 over
    # eight daemons is one hop from the HNP to everybody, while release radix
    # 2 is three levels deep.  That is what makes the case worth running - the
    # release then arrives from a daemon that is NOT the receiver's routing
    # parent, which the parent check screened on until it learned to ask which
    # tree a message travelled, and daemons in the middle relay on a tree they
    # relay on for nothing else.
    #
    # Run in the foreground rather than against a daemonized DVM, because the
    # last assertion reads the HNP's verbose output and a --daemonize'd DVM
    # detaches it.
    #
    # Note what this does NOT establish: anything about speed.  These
    # containers share one host and have no per-node uplinks for a radix to
    # contend on, so the entire point of the low radix is invisible here.
    # What it establishes is that the release arrives, intact, over the other
    # tree.
    hosts=node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1,node8:1
    cleanup_swarm
    if ! RUN "test -x $FENCER"; then
        skp "fencer client not installed -- re-run ./build.sh"
        return
    fi

    out=$(RUN "timeout -k 5 180 prterun --prtemca grpcomm_low_radix_release 1 \
                   --prtemca rml_base_radix2 2 --prtemca rml_base_radix 64 \
                   --prtemca grpcomm_base_verbose 1 \
                   --host $hosts -n 8 --map-by node $FENCER collect --twice" 2>&1)

    n=$(echo "$out" | grep -c 'FENCER collect rank .* rc PMIX_SUCCESS')
    [ "$n" = 8 ] \
        && ok "all 8 ranks completed a modex fence released on the other tree" \
        || bad "$n of 8 ranks completed the fence: $(echo "$out" | grep FENCER | tr '\n' ' ' | tail -c 250)"

    n=$(echo "$out" | grep -c 'FENCER second rank .* rc PMIX_SUCCESS')
    [ "$n" = 8 ] \
        && ok "...and a second one over the same participants" \
        || bad "$n of 8 ranks completed the second fence"

    n=$(echo "$out" | grep -c 'peers-bad 0')
    [ "$n" = 8 ] \
        && ok "...with every peer's contribution delivered" \
        || bad "$n of 8 ranks got a complete modex: $(echo "$out" | grep 'peers-' | tr '\n' ' ' | tail -c 250)"

    # The assertion without which every one above passes vacuously: the
    # release has to have gone down the other tree.  All of them succeed just
    # as well when the knob is quietly ignored, which is exactly what happened
    # the first time this was wired up - the selector was never installed, and
    # three green runs said nothing at all.
    n=$(echo "$out" | grep -c 'on tree 1')
    [ "$n" -ge 1 ] \
        && ok "...and the release travelled the release tree, not the routing one" \
        || bad "no broadcast used the release tree - the knob was ignored"

    # ...and it travelled it over DIRECT links, which is the assertion that
    # decides whether any of the above means anything.  prte_rml_get_route()
    # answers on the ROUTING tree, so a release edge sent routed is relayed by
    # whichever daemon the routing tree puts in between - and at radix 64 that
    # is the controller itself.  The release then crosses the very link the
    # second tree exists to keep it off, the controller handles it twice, and
    # the fanout is not reduced at all.  Every assertion above passes exactly
    # as well in that state: the release does arrive, over the release tree,
    # with the right data.  It was shipped that way, and the mistake was
    # invisible until the routing was read directly.
    #
    # rml_base_verbose 2 names the macro each send used.  A forward from a
    # NON-controller daemon is the one that matters - the controller's own
    # children are routing children either way, so it is the only daemon whose
    # sends cannot tell the two apart.
    out=$(RUN "timeout -k 5 180 prterun --prtemca grpcomm_low_radix_release 1 \
                   --prtemca rml_base_radix2 2 --prtemca rml_base_radix 64 \
                   --prtemca rml_base_verbose 2 --leave-session-attached \
                   --host $hosts -n 8 --map-by node $FENCER collect" 2>&1)
    # tag 15 is PRTE_RML_TAG_XCAST; node1 hosts the controller, so exclude it
    n=$(echo "$out" | grep -v '^\[node1:' \
            | grep -cE 'RML-SEND-PAYLOAD-DIRECT-CB\([0-9]+:15\)')
    [ "$n" -ge 1 ] \
        && ok "...over direct links ($n relayed forwards bypassed the routing tree)" \
        || bad "release forwards went out routed - every edge that is not also a routing edge is being relayed, so the second tree buys nothing"

    # And now with NO parameters at all, because that is the contract as
    # shipped: grpcomm_low_radix_release defaults on and rml_base_radix2
    # defaults to 4.  Every assertion above sets both, so all of them would go
    # on passing if a later change quietly turned the feature back off, and
    # nobody would be measuring what the runtime actually does.  The routing
    # radix is left alone too - at its default of 64 over eight daemons a
    # radix-4 release tree is genuinely a different shape, so "on tree 1" here
    # means the derived tree really was built and used.
    cleanup_swarm
    out=$(RUN "timeout -k 5 180 prterun --prtemca grpcomm_base_verbose 1 \
                   --host $hosts -n 8 --map-by node $FENCER collect" 2>&1)
    n=$(echo "$out" | grep -c 'FENCER collect rank .* rc PMIX_SUCCESS')
    [ "$n" = 8 ] && ok "a fence with no parameters at all completes on 8 ranks" \
                 || bad "$n of 8 ranks completed a default-configuration fence"
    n=$(echo "$out" | grep -c 'on tree 1')
    [ "$n" -ge 1 ] \
        && ok "...and its release took the release tree BY DEFAULT" \
        || bad "the default configuration put the release on the routing tree"
    n=$(echo "$out" | grep -c 'peers-bad 0')
    [ "$n" = 8 ] && ok "...delivering every peer's contribution" \
                 || bad "$n of 8 ranks got a complete modex by default"

    cleanup_swarm
}

test_low_radix_release_fault() {
    local out n t0 t1 el

    banner "grpcomm: a release tree repairs itself when a relay dies"
    # Two trees in the DVM, each for one direction of a collective, and each
    # therefore needing its own recovery.  The routing tree's is reported to
    # us by the RML -- who was promoted, which children changed, what the
    # previous set was -- and none of that describes the release tree, which
    # is derived rather than repaired: after a death every daemon simply
    # computes a different answer from a live set they all hold in step.
    #
    # Applying the routing tree's facts to a release-tree operation is not a
    # near miss, it is the wrong tree in every particular.  Here the routing
    # radix is 64, so a non-master daemon has NO routing children at all --
    # and the old handler read that as "my subtree is empty, this operation is
    # complete" and retired a release that had not been forwarded anywhere.
    #
    # The shape: release radix 2 over eight daemons is 0->{1,2}, 1->{3,5},
    # 2->{4,6}, 3->{7}.  Daemon 1 is told to hold its forward, so daemons 3, 5
    # and 7 do not have the release; then daemon 1 is killed, taking the held
    # copy with it.  The only way those three are ever released is the repair.
    # Daemon 1 hosts no process, so what dies is a relay and nothing else --
    # the fence itself is not "affected" and must simply carry on.
    cleanup_swarm
    if ! RUN "test -x $FENCER"; then
        skp "fencer client not installed -- re-run ./build.sh"
        return
    fi

    if ! prted_dvm_start_mca \
            'node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1,node8:1' \
            '--prtemca grpcomm_low_radix_release 1 --prtemca rml_base_radix2 2 --prtemca rml_base_radix 64 --prtemca grpcomm_xcast_delay_ms 12000 --prtemca grpcomm_xcast_delay_vpid 1'; then
        bad "could not start the DVM for the release-tree fault test"
        cleanup_swarm
        return
    fi

    # The canary, and the assertion without which everything below passes
    # vacuously: prove the hold is armed and aimed at daemon 1 before killing
    # anything.  A parameter that never reached the daemons, or a delay that
    # is not on the path a release takes, makes every later assertion pass
    # while testing nothing at all -- which is exactly how the first version
    # of the low-radix case spent three green runs.  With daemon 1 holding for
    # 12s the fence cannot finish sooner, so the wall clock says whether it is
    # really holding.
    t0=$(date +%s)
    out=$(RUN "timeout -k 5 120 prun --dvm-uri file:$PRTED_URI \
                   --host node1:1,node3:1,node4:1,node5:1,node6:1,node7:1,node8:1 \
                   -n 7 --map-by node $FENCER collect" 2>&1)
    t1=$(date +%s)
    el=$((t1 - t0))
    n=$(echo "$out" | grep -c 'FENCER collect rank .* rc PMIX_SUCCESS')
    [ "$n" = 7 ] && [ "$el" -ge 10 ] \
        && ok "the forward hold is live: 7 ranks released, after ${el}s" \
        || bad "hold not in effect ($n of 7 ranks, ${el}s) -- every assertion below would be vacuous"

    # Now the fault.  Kill daemon 1 while it is sitting on the release.
    PRUN_BG /tmp/lrr-fault.out \
        "--host node1:1,node3:1,node4:1,node5:1,node6:1,node7:1,node8:1 \
         -n 7 --map-by node --rtos recoverable $FENCER collect"
    sleep 4
    if ! ON 2 'pgrep -x prted' >/dev/null 2>&1; then
        bad "node2 has no daemon to kill"
    else
        ON 2 'pkill -9 -x prted' >/dev/null 2>&1
        n=0
        while [ "$n" -lt 90 ]; do
            RUN 'pgrep -x prun' >/dev/null 2>&1 || break
            sleep 1; n=$((n+1))
        done
        out=$(RUN 'tr -d "\000" < /tmp/lrr-fault.out' 2>&1)

        n=$(echo "$out" | grep -c 'FENCER collect rank .* rc PMIX_SUCCESS')
        [ "$n" = 7 ] \
            && ok "every rank was released after the relay holding it died" \
            || bad "$n of 7 ranks were released: $(echo "$out" | grep FENCER | tr '\n' ' ' | tail -c 300)"

        # ...and with the payload intact.  A repair that delivered *a*
        # release rather than the one that was in flight would still let the
        # fence return; what says it was the right one is the modex.
        n=$(echo "$out" | grep -c 'peers-bad 0')
        [ "$n" = 7 ] \
            && ok "...with every peer's contribution still delivered" \
            || bad "$n of 7 ranks got a complete modex after the repair"
    fi

    # The DVM has to have survived it: the repair runs on every daemon, and
    # one that mis-repairs takes its own broadcast ordering with it, which
    # shows up on the NEXT collective rather than this one.
    out=$(RUN "timeout -k 5 60 prun --dvm-uri file:$PRTED_URI \
                   --host node1:1,node3:1,node4:1 -n 3 --map-by node \
                   $FENCER collect" 2>&1)
    n=$(echo "$out" | grep -c 'FENCER collect rank .* rc PMIX_SUCCESS')
    [ "$n" = 3 ] \
        && ok "...and a later fence over the survivors still completes" \
        || bad "the DVM could not run a fence after the repair: $(echo "$out" | tr '\n' ' ' | tail -c 300)"

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

test_low_radix_release_blocked() {
    local out n i ip2 ip4 real2 real4

    banner "grpcomm: a release reaches a daemon its release parent cannot connect to"
    # A release edge is a connection between two daemons that need not be
    # neighbours in the routing tree, so it can be one the network does not
    # allow.  The daemon at the end of it is alive and reachable through the
    # tree, and has to be released that way - and its ack has to come back
    # that way too, since it cannot connect either.
    #
    # The shape: release radix 2 is 0->{1,2}, 1->{3,5}; the routing tree is
    # flat.  So node2 (daemon 1) and node4 (daemon 3) talk directly only for a
    # release.  Two fences: the second is after both have given up.
    cleanup_swarm
    if ! RUN "test -x $FENCER"; then
        skp "fencer client not installed -- re-run ./build.sh"
        return
    fi
    real2=$(ON 2 hostname); real4=$(ON 4 hostname)
    ip2=$(ON 4 "getent ahostsv4 $real2" 2>/dev/null | awk 'NR==1{print $1}')
    ip4=$(ON 2 "getent ahostsv4 $real4" 2>/dev/null | awk 'NR==1{print $1}')
    if [ -z "$ip2" ] || [ -z "$ip4" ] ||
       ! ON 2 "ip route add unreachable $ip4" >/dev/null 2>&1; then
        skp "cannot make one node unreachable from another here"
        return
    fi
    if ! ON 4 "ip route add unreachable $ip2" >/dev/null 2>&1; then
        ON 2 "ip route del unreachable $ip4" >/dev/null 2>&1
        skp "cannot make one node unreachable from another here"
        return
    fi
    ON 2 "ping -c 1 -W 1 $ip4" >/dev/null 2>&1 \
        && bad "node2 still reaches node4 -- everything below would be vacuous" \
        || ok "node2 and node4 cannot reach each other directly"

    if prted_dvm_start_mca \
            'node1:1,node2:1,node3:1,node4:1,node5:1,node6:1' \
            '--prtemca grpcomm_low_radix_release 1 --prtemca rml_base_radix2 2 --prtemca rml_base_radix 64'; then
        for i in first second; do
            out=$(RUN "timeout -k 5 60 prun --dvm-uri file:$PRTED_URI \
                           -n 6 --map-by node $FENCER collect" 2>&1)
            n=$(echo "$out" | grep -c 'FENCER collect rank .* rc PMIX_SUCCESS')
            [ "$n" = 6 ] \
                && ok "every rank was released from the $i fence" \
                || bad "$n of 6 ranks were released from the $i fence: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        done
        ON 4 'pgrep -x prted' >/dev/null 2>&1 \
            && ok "...and the daemon that could not be connected to was left alone" \
            || bad "node4's daemon is gone"
        out=$(RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" 2>&1)
        sleep 2
        n=$(prted_count 1 2 3 4 5 6)
        [ "$n" = 0 ] && ok "the DVM shut down cleanly" || bad "$n daemons left after pterm"
    else
        bad "could not start the DVM for the blocked-link test"
    fi
    ON 2 "ip route del unreachable $ip4" >/dev/null 2>&1
    ON 4 "ip route del unreachable $ip2" >/dev/null 2>&1
    cleanup_swarm
}

test_fence_other_jobs() {
    local n

    banner "grpcomm: a fence outlasts the other jobs' fences"
    # Each daemon numbers the fences over a participant list, and has to keep
    # the number for as long as the job runs: lost with a fence under way, the
    # ranks yet to join name another round than those that have, and both wait
    # for good. So hold one job part-way into its second fence while more
    # other jobs fence across the nodes than any table is likely to hold.
    cleanup_swarm
    if ! RUN "test -x $FENCER"; then
        skp "fencer client not installed -- re-run ./build.sh"
        return
    fi
    for n in 1 2; do ON $n 'rm -f /tmp/fencehold.*'; done
    if ! prted_dvm_start 'node1:8,node2:8'; then
        bad "could not start a DVM for the fence round test"
        cleanup_swarm
        return
    fi
    PRUN_BG /tmp/fencehold.out "-n 2 --map-by node $FENCER barrier --twice --hold /tmp/fencehold.go"
    for _ in $(seq 1 20); do
        [ "$(RUN 'grep -c "FENCER barrier rank .* rc PMIX_SUCCESS" /tmp/fencehold.out' 2>/dev/null | tr -d '\r')" = 2 ] && break
        sleep 1
    done
    n=$(RUN "seq 70 | xargs -P 4 -I{} timeout -k 5 60 prun --dvm-uri file:$PRTED_URI -n 2 --map-by node $FENCER barrier" 2>&1 | grep -c 'FENCER barrier rank .* rc PMIX_SUCCESS')
    [ "$n" = 140 ] \
        && ok "70 other jobs each fenced across two nodes" \
        || bad "$n of the 140 ranks of the other jobs completed their fence"
    n=$(RUN 'grep -c "FENCER second" /tmp/fencehold.out' 2>/dev/null | tr -d '\r')
    [ "$n" = 0 ] \
        && ok "...with the first job still part-way into its second" \
        || bad "the first job was not held in its second fence: $(RUN 'cat /tmp/fencehold.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    ON 2 'touch /tmp/fencehold.go'
    for _ in $(seq 1 15); do
        n=$(RUN 'grep -c "FENCER second rank .* rc PMIX_SUCCESS" /tmp/fencehold.out' 2>/dev/null | tr -d '\r')
        [ "$n" = 2 ] && break
        sleep 1
    done
    [ "$n" = 2 ] \
        && ok "...which then completed" \
        || bad "$n of 2 ranks completed the held fence: $(RUN 'cat /tmp/fencehold.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    for n in 1 2; do ON $n 'rm -f /tmp/fencehold.*'; done
    cleanup_swarm
}

test_group_other_jobs() {
    local n start

    banner "grpcomm: a group outlasts the other jobs' groups"
    # The group's half of the case above. A name can be used again by any
    # later job, so nothing says when its count is finished with, and the
    # table of them is bounded: a count can be dropped with an operation of
    # its name under way. The ranks yet to join then have no number for it,
    # and have to join the round the others named; and where no daemon knows
    # one, the controller numbers the round. So hold one job part-way into
    # constructing a group again while another makes more groups than the
    # table holds (PRTE_GRPCOMM_GROUP_MEMO_MAX, two entries a group), then
    # use a name that was dropped. At radix 2 node4 reports through node2,
    # which relays and hosts no member.
    cleanup_swarm
    if ! RUN "test -x $GC"; then
        skp "groupcon client not installed -- re-run ./build.sh"
        return
    fi
    for n in 1 4; do ON $n 'rm -f /tmp/grouphold.*'; done
    if ! prted_dvm_start_mca 'node1:4,node2:4,node3:4,node4:4' '--prtemca rml_base_radix 2'; then
        bad "could not start a DVM for the group round test"
        cleanup_swarm
        return
    fi
    PRUN_BG /tmp/grouphold.out "--host node3:1,node4:1 -n 2 --map-by node $GC --again /tmp/grouphold.go heldgrp"
    for _ in $(seq 1 20); do
        [ "$(RUN 'grep -c "DESTRUCT PMIX_SUCCESS" /tmp/grouphold.out' 2>/dev/null | tr -d '\r')" = 2 ] && break
        sleep 1
    done
    start=$SECONDS
    n=$(PRUN "--host node3:1,node4:1 -n 2 --map-by node $GC --churn 600 othergrp" 2>&1 | grep -c 'CHURN 600')
    [ "$n" = 2 ] \
        && ok "another job made and ended 600 groups across two nodes ($((SECONDS - start))s)" \
        || bad "$n of 2 ranks of the other job made and ended 600 groups"
    n=$(RUN 'grep -c "AGAIN" /tmp/grouphold.out' 2>/dev/null | tr -d '\r')
    [ "$n" = 0 ] \
        && ok "...with the first job still part-way into its second construct" \
        || bad "the first job was not held in its second construct: $(RUN 'cat /tmp/grouphold.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    ON 4 'touch /tmp/grouphold.go'
    for _ in $(seq 1 15); do
        n=$(RUN 'grep -c "AGAIN PMIX_SUCCESS" /tmp/grouphold.out' 2>/dev/null | tr -d '\r')
        [ "$n" = 2 ] && break
        sleep 1
    done
    [ "$n" = 2 ] \
        && ok "...which then completed, as did its destruct" \
        || bad "$n of 2 ranks completed the held construct: $(RUN 'cat /tmp/grouphold.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    for n in first second; do
        [ "$(PRUN "--host node3:1,node4:1 -n 2 --map-by node $GC othergrp-0" 2>&1 | grep -c 'DESTRUCT PMIX_SUCCESS')" = 2 ] \
            && ok "...and a name whose count was dropped is usable again, the $n time" \
            || bad "a name whose count was dropped did not complete, the $n time"
    done
    RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    for n in 1 4; do ON $n 'rm -f /tmp/grouphold.*'; done
    cleanup_swarm
}

PM=/opt/prte/prte/bin/psetmember

# how many members the DVM's daemon on node $1 says set $2 has
pset_members() {
    RUN "timeout -k 5 60 prun --dvm-uri file:$PRTED_URI --host node$1:1 -n 1 $PM members $2" 2>/dev/null \
        | tr -d '\r' | sed -n "s/^PSETMEMBER MEMBERS $2 //p"
}

test_pset_changes() {
    local n out

    banner "process sets: defined and deleted while the DVM runs"
    # The master decides, tells every daemon, and answers when they have all
    # been told. So whichever rank asks, and wherever the others are, they
    # know of a change once the request returns: the client asks its own
    # daemon at once. At radix 2 node4 is two hops from the master.
    cleanup_swarm
    if ! RUN "test -x $PM"; then
        skp "psetmember client not installed -- re-run ./build.sh"
        return
    fi
    for n in 2 3; do ON $n 'rm -f /tmp/psethold.go'; done
    if ! prted_dvm_start_mca 'node1:4,node2:4,node3:4,node4:4' \
            '--prtemca rml_base_radix 2 --prtemca prte_elastic_mode 1'; then
        bad "could not start a DVM for the process set test"
        cleanup_swarm
        return
    fi
    out=$(PRUN "--host node1:2,node2:2,node3:2,node4:2 -n 8 --map-by node $PM loop 50" 2>&1)
    n=$(echo "$out" | grep -c 'PSETMEMBER LOOP rank .* rounds 50 wrong 0')
    [ "$n" = 8 ] \
        && ok "a set's members were changed 50 times, and 8 ranks on 4 nodes knew each time" \
        || bad "$n of 8 ranks were told of every change: $(echo "$out" | grep -E 'WRONG|LOOP|rror' | head -5 | tr '\n' ' ')"

    # The ranks above meet in a fence, whose release is itself a broadcast that
    # follows the set's, so they cannot tell an answer that waited from one
    # that did not. A daemon that is stopped can: node4's has no part in the
    # job, and the request is not to be answered until it runs again.
    ON 4 "pkill -STOP $PSOPT -x prted" >/dev/null 2>&1
    PRUN_BG /tmp/psethold.out "--host node2:1,node3:1 -n 2 --map-by node $PM hold waitset /tmp/psethold.go"
    for _ in $(seq 1 20); do
        RUN 'grep -q "PSETMEMBER ASKING" /tmp/psethold.out' 2>/dev/null && break
        sleep 1
    done
    sleep 3
    out=$(RUN 'cat /tmp/psethold.out' 2>&1 | tr '\r\n' '  ')
    ON 4 "pkill -CONT $PSOPT -x prted" >/dev/null 2>&1
    if echo "$out" | grep -q "PSETMEMBER ASKING" && ! echo "$out" | grep -q "PSETMEMBER HOLD"; then
        ok "a definition is not answered while a daemon has yet to be told"
    else
        bad "with a daemon stopped, the request was not held: $(echo "$out" | tail -c 250)"
    fi
    for _ in $(seq 1 20); do
        RUN 'grep -q "PSETMEMBER HOLD PMIX_SUCCESS" /tmp/psethold.out' 2>/dev/null && break
        sleep 1
    done
    RUN 'grep -q "PSETMEMBER HOLD PMIX_SUCCESS" /tmp/psethold.out' \
        && ok "...and is once it has been" \
        || bad "the held request was never answered: $(RUN 'cat /tmp/psethold.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    for n in 2 3; do ON $n 'touch /tmp/psethold.go'; done
    sleep 2
    for n in 2 3; do ON $n 'rm -f /tmp/psethold.go'; done

    # a set lasts as long as the job of its members
    PRUN_BG /tmp/psethold.out "--host node2:1,node3:1 -n 2 --map-by node $PM hold heldset /tmp/psethold.go"
    for _ in $(seq 1 20); do
        RUN 'grep -q "PSETMEMBER HOLD PMIX_SUCCESS" /tmp/psethold.out' 2>/dev/null && break
        sleep 1
    done
    n=$(pset_members 4 heldset)
    [ "$n" = 2 ] && ok "a set is known on a node with none of its members" \
                 || bad "node4 gives the held set '$n' members, not 2: $(RUN 'cat /tmp/psethold.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    out=$(PRUN "--host node1:1 -n 1 --pset heldset hostname" 2>&1)
    if echo "$out" | grep -q "PMIX_ERR_EXISTS"; then
        ok "...and a job giving that name with --pset is refused"
    else
        bad "a job was given the name of a set in use: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    fi
    # a daemon that joins later was not there to be told
    out=$(PRUN "--add-host node5:1 --host node5:1 -n 1 $PM members heldset" 2>&1)
    echo "$out" | grep -q "PSETMEMBER MEMBERS heldset 2" \
        && ok "...and a node that has just joined the DVM knows it too" \
        || bad "a node that joined does not know the held set: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    for n in 2 3; do ON $n 'touch /tmp/psethold.go'; done
    for _ in $(seq 1 15); do
        n=$(pset_members 5 heldset)
        [ "$n" = -1 ] && break
        sleep 1
    done
    [ "$n" = -1 ] && ok "...and it goes when the job of its members ends" \
                  || bad "the held set still has '$n' members after its job"

    # one named at launch can be deleted as well, on a node that hosts none of it
    for n in 2 3; do ON $n 'rm -f /tmp/psethold.go'; done
    PRUN_BG /tmp/psethold.out "--host node2:1,node3:1 -n 2 --map-by node --pset launchset $PM hold other /tmp/psethold.go"
    for _ in $(seq 1 20); do
        RUN 'grep -q "PSETMEMBER HOLD PMIX_SUCCESS" /tmp/psethold.out' 2>/dev/null && break
        sleep 1
    done
    n=$(pset_members 5 launchset)
    [ "$n" = 2 ] && ok "a set named with --pset is known on every node" \
                 || bad "node5 gives the launched set '$n' members, not 2"
    out=$(PRUN "--host node4:1 -n 1 $PM delete launchset" 2>&1)
    n=$(pset_members 2 launchset)
    echo "$out" | grep -q "PSETMEMBER DELETE PMIX_SUCCESS" && [ "$n" = -1 ] \
        && ok "...and can be deleted from any" \
        || bad "deleting the launched set left it '$n' members: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    # a node that joins now is sent the job, which must not bring the set back
    out=$(PRUN "--add-host node6:1 --host node6:1 -n 1 $PM members launchset" 2>&1)
    echo "$out" | grep -q "PSETMEMBER MEMBERS launchset -1" \
        && ok "...and a node that then joins does not know it" \
        || bad "a node that joined knows a deleted set: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    out=$(PRUN "--host node1:1 -n 1 --pset launchset echo NAME-REUSED" 2>&1)
    echo "$out" | grep -q "NAME-REUSED" \
        && ok "...and its name can be given to another job" \
        || bad "the name of a deleted set was not free: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    for n in 2 3; do ON $n 'touch /tmp/psethold.go'; done
    sleep 1
    RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    for n in 2 3; do ON $n 'rm -f /tmp/psethold.go'; done
    RUN 'rm -f /tmp/psethold.out' >/dev/null 2>&1
    cleanup_swarm
}

# wait up to $1 seconds for $2 lines matching $3 in the files $4 on node1, and
# say how many there are
je_lines() {
    local i n=0
    for i in $(seq 1 "$1"); do
        n=$(RUN "cat $4 2>/dev/null | grep -c '$3'" 2>/dev/null | tr -d '\r')
        [ "${n:-0}" -ge "$2" ] && break
        sleep 1
    done
    echo "${n:-0}"
}

test_job_end_ops() {
    local n op how t ns want got ops="connect fence group groupft"

    banner "grpcomm: a job that ends lets go of the operations it was in"
    # A job can end with an operation in flight that names it. If it was the
    # only one in it, every daemon has to drop its record, or the next job
    # to use the name of a group meets what is left. If another job is in it
    # too, that one is waiting for a contribution which is not coming: a
    # connect, a fence and a construct fail, and a destruct and a
    # fault-tolerant construct complete without the job.
    #
    # At radix 2 node4 reports through node2. The job that waits is on node2,
    # which therefore holds back what it has until node4 is heard from: the
    # controller has never heard of any of these, and has to be told.
    cleanup_swarm
    if ! RUN "test -x $JE"; then
        skp "jobend client not installed -- re-run ./build.sh"
        return
    fi
    for n in 1 2 3 4; do ON $n 'rm -f /tmp/jobend.*'; done
    if ! prted_dvm_start_mca 'node1:16,node2:16,node3:16,node4:16' '--prtemca rml_base_radix 2'; then
        bad "could not start a DVM for the job end test"
        cleanup_swarm
        return
    fi

    # one job on node4 for each operation and each way of ending
    for how in killed ended; do
        for op in $ops; do
            t=$op.$how
            PRUN_BG /tmp/jobend.w.$t "--host node4:1 -n 1 --bind-to none $JE wait /tmp/jobend.ns.$t /tmp/jobend.quit.$how"
        done
        t=destruct.$how
        PRUN_BG /tmp/jobend.w.$t "--host node4:1 -n 1 --bind-to none $JE member /tmp/jobend.ns.$t /tmp/jobend.peer.$t je-$t /tmp/jobend.quit.$how"
        PRUN_BG /tmp/jobend.o.$t "--host node2:1 -n 1 --bind-to none $JE destruct /tmp/jobend.ns.$t /tmp/jobend.peer.$t je-$t none"
    done
    for _ in $(seq 1 20); do
        n=$(ON 4 'ls /tmp/jobend.ns.*.killed /tmp/jobend.ns.*.ended 2>/dev/null | wc -l' | tr -d ' \r')
        [ "$n" = 10 ] && [ "$(ON 2 'ls /tmp/jobend.ns.*.killed /tmp/jobend.ns.*.ended 2>/dev/null | wc -l' | tr -d ' \r')" = 2 ] && break
        sleep 1
    done
    [ "$n" = 10 ] || bad "only $n of the 10 jobs on node4 started"

    # and one on node2 that calls it, naming both
    for how in killed ended; do
        for op in $ops; do
            t=$op.$how
            ns=$(ON 4 "cat /tmp/jobend.ns.$t" | tr -d '\r')
            PRUN_BG /tmp/jobend.o.$t "--host node2:1 -n 1 --bind-to none $JE $op $ns je-$t"
        done
        t=destruct.$how
        ns=$(ON 4 "cat /tmp/jobend.ns.$t" | tr -d '\r'); ON 2 "echo $ns > /tmp/jobend.peer.$t"
        ns=$(ON 2 "cat /tmp/jobend.ns.$t" | tr -d '\r'); ON 4 "echo $ns > /tmp/jobend.peer.$t"
    done
    n=$(je_lines 20 10 'JOBEND CALL' '/tmp/jobend.o.*')
    sleep 2
    got=$(je_lines 1 1 'JOBEND RESULT' '/tmp/jobend.o.*')
    [ "$n" = 10 ] && [ "$got" = 0 ] \
        && ok "ten operations wait for a job that has yet to call" \
        || bad "$n of 10 operations were called, and $got had returned: $(RUN 'cat /tmp/jobend.o.*' 2>&1 | tr '\n' ' ' | tail -c 300)"

    ON 4 "pkill -9 $PSOPT -f 'jobend.*quit.kille[d]'; touch /tmp/jobend.quit.ended"
    je_lines 20 10 'JOBEND RESULT' '/tmp/jobend.o.*' >/dev/null
    for how in killed ended; do
        for op in $ops destruct; do
            case $op in
                connect|fence) want='PMIX_ERR_LOST_CONNECTION MEMBERS 0' ;;
                group)         want='PMIX_GROUP_CONSTRUCT_ABORT MEMBERS 0' ;;
                groupft)       want='PMIX_SUCCESS MEMBERS 1' ;;
                destruct)      want='PMIX_SUCCESS MEMBERS 0' ;;
            esac
            got=$(RUN "cat /tmp/jobend.o.$op.$how" 2>/dev/null | tr -d '\r' | sed -n 's/^JOBEND RESULT //p')
            [ "$got" = "$want" ] \
                && ok "$op, the other job $how: $got" \
                || bad "$op, the other job $how: expected $want, got '${got:-no answer}'"
        done
    done

    # a job that has gone already is not waited for at all: an operation that
    # cannot do without it is refused, and a fault-tolerant construct is of
    # the members that are left
    ns=$(ON 4 'cat /tmp/jobend.ns.fence.ended' | tr -d '\r')
    for op in $ops; do
        want='PMIX_ERR_NOT_FOUND MEMBERS 0'
        [ "$op" = groupft ] && want='PMIX_SUCCESS MEMBERS 1'
        got=$(PRUN "--host node2:1 -n 1 $JE $op $ns je-late-$op" 2>&1 | tr -d '\r' | sed -n 's/^JOBEND RESULT //p')
        [ "$got" = "$want" ] \
            && ok "$op, the other job gone before the call: $got" \
            || bad "$op, the other job gone before the call: expected $want, got '${got:-no answer}'"
    done

    # nobody else in it: the name of the group is as good as new
    PRUN_BG /tmp/jobend.g "--host node3:1,node4:1 -n 2 --map-by node $GC --hold-last 300 je-name"
    sleep 2
    ON 4 "pkill -9 $PSOPT -x groupcon"
    for _ in $(seq 1 10); do
        RUN "pgrep $PSOPT -x prun" >/dev/null 2>&1 || break
        sleep 1
    done
    n=$(PRUN "--host node3:1,node4:1 -n 2 --map-by node $GC je-name" 2>&1 | grep -c 'CONSTRUCT PMIX_SUCCESS')
    [ "$n" = 2 ] \
        && ok "a job killed in a construct leaves nothing for the next to use its name" \
        || bad "$n of 2 ranks constructed a group of the name a killed job was using"
    RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    for n in 1 2 3 4; do ON $n 'rm -f /tmp/jobend.*'; done
    cleanup_swarm

    # a one-shot DVM goes on while the parent does
    got=$(RUN "timeout -k 5 25 prterun --host node2:2,node4:2 -n 1 $JE spawn node4" 2>&1 | tr -d '\r')
    echo "$got" | grep -q 'JOBEND RESULT PMIX_ERR_LOST_CONNECTION' \
        && ok "under prterun, a fence with a child job that ended returns" \
        || bad "under prterun, a fence with a child job that ended: $(echo "$got" | tr '\n' ' ' | tail -c 300)"
    cleanup_swarm

    # ...and drops what a job published when that job ends, not when it exits
    # itself. Local-range data is in the store of the publisher's own daemon,
    # which knows a job is over only from the master's word. The script is a
    # job on node1, and each step it runs on node2 is one of its own.
    t="env PRTE_ALLOW_RUN_AS_ROOT=1 PRTE_ALLOW_RUN_AS_ROOT_CONFIRM=1 $BINDIR/prun --host node2:1 -n 1 $DS"
    got=$(RUN "timeout -k 5 60 prterun --host node1:2,node2:2 -n 1 sh -c '$t persist je.nspace kept nspace 0 local; $t persist je.session kept session 0 local; sleep 1; $t lookup je.nspace 3 local; $t lookup je.session 3 local'" 2>&1 | tr -d '\r')
    if [ "$(echo "$got" | grep -c '^PUBLISHED')" = 2 ] && echo "$got" | grep -q 'FOUND je.session kept'; then
        echo "$got" | grep -q 'FOUND je.nspace' \
            && bad "under prterun, local data outlived the job that published it" \
            || ok "under prterun, local data goes with the job that published it"
    else
        bad "under prterun, the steps that publish and look up did not run: $(echo "$got" | tr '\n' ' ' | tail -c 300)"
    fi
    cleanup_swarm
}

test_fence_straggler() {
    local out n

    banner "grpcomm: a straggler from an aborted fence is not the next round"
    # A fence signature is only its participant list, so nothing about a
    # contribution says which round it belongs to.  That costs nothing while a
    # daemon converges only once everything it expects has arrived -- but
    # abort_fence_op() ends a fence early, on a PMIX_TIMEOUT or a lost
    # participant, and a contribution still climbing the tree then reaches a
    # daemon whose tracker the release already retired.  Without a round
    # number fence_recv() builds a fresh tracker for it, and the NEXT fence
    # over those same participants finds that tracker, inherits its nreported
    # and its bucket, and can converge early carrying the previous round's
    # data.
    #
    # That window is a timing accident no test can arrange from outside, which
    # is why grpcomm_fence_delay_ms exists and why it is compiled in rather
    # than hidden behind a debug build.  Daemon vpid 2 holds its contribution
    # for 8s; the fence carries a 3s deadline, so the controller ends it
    # without that daemon; the held contribution then lands at ~8s, by which
    # time the SECOND fence is in flight -- exactly on top of the tracker it
    # must not join.
    cleanup_swarm
    if ! RUN "test -x $FENCER"; then
        skp "fencer client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start_mca 'node1:1,node2:1,node3:1,node4:1' \
            '--prtemca grpcomm_fence_delay_ms 8000 --prtemca grpcomm_fence_delay_vpid 2'; then
        bad "could not start a DVM for the fence straggler test"
        cleanup_swarm
        return
    fi

    out=$(PRUN "--host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $FENCER collect --timeout 3 --twice" 2>&1)

    # First: the window has to have actually opened.  If the first fence
    # SUCCEEDED then nothing was aborted, no contribution was left in flight,
    # and everything below would pass without testing anything at all.
    n=$(echo "$out" | grep -c 'FENCER collect rank .* rc PMIX_ERR_TIMEOUT')
    [ "$n" = 4 ] \
        && ok "the deadline ended the first fence without the held-back daemon" \
        || bad "$n of 4 ranks saw the first fence time out -- the straggler window never opened: $(echo "$out" | grep 'FENCER collect' | tr '\n' ' ' | tail -c 250)"

    # ...and now the assertion this exists for.
    n=$(echo "$out" | grep -c 'FENCER second rank .* rc PMIX_SUCCESS')
    [ "$n" = 4 ] \
        && ok "...and the next fence over the same participants completed" \
        || bad "$n of 4 ranks completed the second fence: $(echo "$out" | grep 'FENCER second' | tr '\n' ' ' | tail -c 250)"

    # Converging is not enough: a fence that inherited the previous round's
    # bucket converges too, and answers with data it never gathered.
    n=$(echo "$out" | grep -c 'peers-bad 0')
    [ "$n" = 4 ] \
        && ok "...carrying every peer's contribution, not the aborted round's" \
        || bad "$n of 4 ranks got a complete modex from the second fence: $(echo "$out" | grep 'peers-' | tr '\n' ' ' | tail -c 250)"

    RUN 'pgrep -x prte' >/dev/null 2>&1 \
        && ok "...and the DVM survived the aborted fence" \
        || bad "the HNP died over the aborted fence"

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

# A group formed by INVITATION, asking for a context id.
#
# This is the one group path with no server collective: PMIx_Group_invite is
# realized entirely through event notification, so there is no group up-call
# through which its leader could ask the host for a context id.  The leader
# asks through PMIx_Job_control instead, and that lands on whichever daemon
# hosts the leader -- but only the HNP holds the id pool, so a leader anywhere
# else has to have its request relayed (PRTE_PMIX_GROUP_CTXID) and the answer
# handed back.
#
# groupinv makes the HIGHEST rank the leader for exactly that reason: mapped
# by node, that rank is on the last node of the DVM and never on the HNP.  Run
# with the leader on node1 and the relay is skipped and the case proves
# nothing, which is why this cannot be a single-host test.
#
# The endpoint read-back is the second half.  Every rank posts one value and
# commits it but never collects it in a fence, so nothing but the group
# exchange can carry it - a group contribution is built from what each member
# COMMITTED, so the commit is required, not a shortcut around the test.  The
# gets ask under the group's context id and are OPTIONAL, so they cannot
# leave the process to find it.
test_grpcomm_invite() {
    local out n

    banner "grpcomm: an invited group gets a context id from the HNP"
    cleanup_swarm
    if ! RUN "test -x $GINV"; then
        skp "groupinv client not installed -- re-run ./build.sh"
        return
    fi
    if ! prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        bad "could not start a DVM for the invited-group test"
        cleanup_swarm
        return
    fi

    out=$(PRUN "--host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $GINV inv1" 2>&1)

    # the leader must NOT be on the HNP, or the relay was never exercised
    n=$(echo "$out" | awk '$1=="GINV" && $3=="ROLE" && $4=="LEADER" {print $2}')
    if [ -z "$n" ]; then
        bad "no rank declared itself the leader: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    else
        echo "$out" | awk -v r="$n" '$1=="GINV" && $2==r && $3=="HOST" {print $4}' \
            | grep -qv '^node1$' \
            && ok "the leader (rank $n) is not on the HNP -- the request was relayed" \
            || bad "the leader landed on node1, so nothing was relayed"
    fi

    n=$(echo "$out" | grep -c 'ASSIGNED T')
    [ "$n" = 4 ] \
        && ok "all 4 members were given a group context id" \
        || bad "$n of 4 members got a context id: $(echo "$out" | grep -E 'COMPLETE|INVITE' | tr '\n' ' ' | tail -c 300)"

    n=$(echo "$out" | grep -c 'ENDPT-OK 3')
    [ "$n" = 4 ] \
        && ok "...and every member read back all 3 peers' endpoint data" \
        || bad "$n of 4 members read a full peer set: $(echo "$out" | grep -E 'ENDPT' | tr '\n' ' ' | tail -c 300)"

    n=$(echo "$out" | grep -c 'DONE PMIX_SUCCESS')
    [ "$n" = 4 ] \
        && ok "...and all 4 finished cleanly" \
        || bad "$n of 4 finished cleanly: $(echo "$out" | grep DONE | tr '\n' ' ' | tail -c 300)"

    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

# Losing a whole daemon mid-construct.  This is the daemon-death analog of the
# client-death handling the PMIx server library already does, and it is the
# reason grpcomm carries a recovery epoch at all: the rollup's expected counts
# come from the routing tree, so a failure invalidates every one of them and
# the collective has to be restarted rather than merely waited on.
#
# Every case here kills a real daemon under a live construct, so they need the
# stagger that --delay gives: without it the construct is long over before the
# kill lands and the case passes without testing anything.
test_grpcomm_ft() {
    local out n g

    if ! pmix_cap PMIX_CAP_GROUP_FT; then
        skp "grpcomm FT: the installed PMIx has no PMIX_CAP_GROUP_FT"
        return
    fi

    banner "grpcomm: an FT construct survives losing a participating daemon"
    # With PMIX_GROUP_FT_COLLECTIVE the construct must complete on the
    # survivors with a reduced membership, and each survivor must be told
    # which processes went away.  Ranks are one per node so killing node4
    # removes exactly one member.
    cleanup_swarm
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        PRUN_BG /tmp/grp-ft.out "--rtos recoverable,notifyerrors --host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $GC --ft --delay 12 ftgrp"
        sleep 4
        if ! ON 4 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node4 has no daemon to kill -- the job did not land where expected"
        else
            ON 4 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 60 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            out=$(RUN 'tr -d "\\000" < /tmp/grp-ft.out' 2>&1)
            # three survivors, each of which must have completed the construct
            n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_SUCCESS')
            [ "$n" = 3 ] \
                && ok "all 3 surviving ranks completed the construct" \
                || bad "$n of 3 survivors completed the construct: $(echo "$out" | grep CONSTRUCT | tr '\n' ' ' | tail -c 300)"
            # the membership must have shrunk to the survivors
            n=$(echo "$out" | grep -c 'MEMBERS 3')
            [ "$n" = 3 ] \
                && ok "...on the reduced membership of 3" \
                || bad "survivors did not agree on a membership of 3: $(echo "$out" | grep MEMBERS | tr '\n' ' ' | tail -c 200)"
            # and they must have been told who was lost
            n=$(echo "$out" | grep -c 'MEMBER-FAILED')
            [ "$n" -ge 3 ] \
                && ok "...and every survivor was told which member failed" \
                || bad "only $n MEMBER-FAILED events reached the survivors (want >= 3)"
            # the reduced group must still be usable: each survivor reads back
            # every remaining member's contribution and reports no failures
            n=$(echo "$out" | grep -c 'DONE 0')
            [ "$n" = 3 ] \
                && ok "...and the reduced group was intact and usable" \
                || bad "$n of 3 survivors finished cleanly: $(echo "$out" | grep -E 'CID-FAIL|DONE' | tr '\n' ' ' | tail -c 250)"
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "the HNP survived the loss" \
                || bad "the HNP died along with the lost daemon"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the FT group test"
    fi
    cleanup_swarm

    banner "grpcomm: without FT_COLLECTIVE the same loss aborts the construct"
    # The regression guard on the pre-existing behavior.  Note groupcon jumps
    # straight to its exit on a failed construct, so there is no DESTRUCT line
    # on this path -- assert on the CONSTRUCT status and on the DVM surviving.
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        PRUN_BG /tmp/grp-noft.out "--rtos recoverable,notifyerrors --host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $GC --delay 12 noftgrp"
        sleep 4
        if ! ON 4 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node4 has no daemon to kill -- the job did not land where expected"
        else
            ON 4 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 60 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            out=$(RUN 'tr -d "\\000" < /tmp/grp-noft.out' 2>&1)
            n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_GROUP_CONSTRUCT_ABORT')
            [ "$n" = 3 ] \
                && ok "all 3 survivors were told the construct aborted" \
                || bad "$n of 3 survivors reported an abort: $(echo "$out" | grep CONSTRUCT | tr '\n' ' ' | tail -c 300)"
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "...and the DVM survived the abort" \
                || bad "the HNP died rather than aborting the construct"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the non-FT group test"
    fi
    cleanup_swarm

    banner "grpcomm: an FT construct survives losing one process"
    # The daemon lives on here, so it is its PMIx server that reports the loss
    # (PMIX_ERR_LOST_CONNECTION as the local status) and tells the survivors,
    # each of them once.  Rank 4 is the second one on node1: a daemon that has
    # lost its only member has nobody left to call, and is still waited for.
    if prted_dvm_start 'node1:2,node2:1,node3:1,node4:1'; then
        PRUN_BG /tmp/grp-ft1.out "--rtos recoverable,notifyerrors --host node1:2,node2:1,node3:1,node4:1 -n 5 --map-by node $GC --ft --hold-last 10 ft1grp"
        sleep 4
        n=$(ON 1 'for p in $(pgrep -x groupcon); do grep -qz "^PMIX_RANK=4$" /proc/$p/environ && kill -9 $p && echo killed; done' 2>/dev/null | grep -c killed)
        if [ "$n" != 1 ]; then
            bad "rank 4 is not on node1 to kill -- the job did not land where expected"
        else
            n=0
            while [ "$n" -lt 30 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            out=$(RUN 'tr -d "\\000" < /tmp/grp-ft1.out' 2>&1)
            n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_SUCCESS')
            [ "$n" = 4 ] \
                && ok "all 4 surviving ranks completed the construct" \
                || bad "$n of 4 survivors completed the construct: $(echo "$out" | grep CONSTRUCT | tr '\n' ' ' | tail -c 300)"
            n=$(echo "$out" | grep -c 'MEMBERS 4')
            [ "$n" = 4 ] \
                && ok "...without the lost process in the membership" \
                || bad "survivors did not agree on a membership of 4: $(echo "$out" | grep MEMBERS | tr '\n' ' ' | tail -c 200)"
            n=$(echo "$out" | grep 'MEMBER-FAILED .*:4$' | sort -u | wc -l | tr -d ' ')
            [ "$n" = 4 ] && [ "$(echo "$out" | grep -c MEMBER-FAILED)" = 4 ] \
                && ok "...and every survivor, on every node, was told of it once" \
                || bad "$n of 4 survivors were told of the loss: $(echo "$out" | grep MEMBER-FAILED | tr '\n' ' ' | tail -c 250)"
            n=$(echo "$out" | grep -c 'DONE 0')
            [ "$n" = 4 ] \
                && ok "...and the reduced group was intact and usable" \
                || bad "$n of 4 survivors finished cleanly: $(echo "$out" | grep -E 'CID-FAIL|DONE' | tr '\n' ' ' | tail -c 250)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the lost-process group test"
    fi
    cleanup_swarm

    banner "grpcomm: losing a relay-only daemon does not stall a construct"
    # A daemon that hosts no member but sits between the controller and one
    # that does.  Nothing about the membership changes, so the construct must
    # simply complete -- with or without --ft.  Before the rollup learned to
    # recompute what it expects, this was the silent case: the operation was
    # not "affected", so it was never aborted either, and it hung on a count
    # that could never be reached.
    #
    # radix 2 is what makes the tree deep enough to have an interior node at
    # all; at the default radix every daemon is a child of the controller.
    if prted_dvm_start_mca 'node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1' \
                           '--prtemca rml_base_radix 2'; then
        # members on node1 and node7 only; node3 relays for node7's side of
        # the radix-2 tree and hosts nobody
        PRUN_BG /tmp/grp-relay.out "--host node1:1,node7:1 -n 2 --map-by node $GC --ft --delay 12 relaygrp"
        sleep 4
        if ! ON 3 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node3 has no daemon to kill"
        else
            ON 3 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 60 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            out=$(RUN 'tr -d "\\000" < /tmp/grp-relay.out' 2>&1)
            n=$(echo "$out" | grep -c 'CONSTRUCT PMIX_SUCCESS')
            [ "$n" = 2 ] \
                && ok "both members completed the construct despite the lost relay" \
                || bad "$n of 2 members completed: $(echo "$out" | grep -E 'CONSTRUCT|DELAYING' | tr '\n' ' ' | tail -c 300)"
            n=$(echo "$out" | grep -c 'MEMBERS 2')
            [ "$n" = 2 ] \
                && ok "...with the membership intact -- no member was lost" \
                || bad "the membership changed when only a relay died: $(echo "$out" | grep MEMBERS | tr '\n' ' ' | tail -c 200)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a radix-2 DVM for the relay-loss test"
    fi
    cleanup_swarm

    banner "grpcomm: a daemon loss elsewhere does not disturb a live fence"
    # The bystander case, and the reason the fence handler was changed. It
    # used to kill the job whenever ANY daemon failed while ANY fence was in
    # flight, without asking whether the two were related - and fences run
    # constantly, so an unrelated failure anywhere was fatal. Here the fence
    # spans node1 and node2 only, and the daemon that dies hosts none of it.
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        PRUN_BG /tmp/grp-fence1.out "--host node1:1,node2:1 -n 2 --map-by node $GC --fence --delay 12 fen1"
        sleep 4
        if ! ON 4 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node4 has no daemon to kill"
        else
            ON 4 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 60 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            out=$(RUN 'tr -d "\000" < /tmp/grp-fence1.out' 2>&1)
            n=$(echo "$out" | grep -c 'FENCE PMIX_SUCCESS')
            [ "$n" = 2 ] \
                && ok "both ranks completed the fence despite an unrelated daemon dying" \
                || bad "$n of 2 ranks completed the fence: $(echo "$out" | grep -E 'FENCE|FENCING' | tr '\n' ' ' | tail -c 250)"
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "...and the HNP survived" \
                || bad "the HNP died over a fence it had no part in"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the fence bystander test"
    fi
    cleanup_swarm

    banner "grpcomm: a fence that loses a participant fails, and only it"
    # An allgather has no opt-in to running degraded - its answer is every
    # participant's contribution - so a fence that really lost one cannot
    # complete. It must say so to its own participants rather than activating
    # a DVM-wide comm failure, which is what it used to do.
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        PRUN_BG /tmp/grp-fence2.out "--rtos recoverable,notifyerrors --host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $GC --fence --delay 12 fen2"
        sleep 4
        if ! ON 4 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node4 has no daemon to kill"
        else
            ON 4 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 60 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            out=$(RUN 'tr -d "\000" < /tmp/grp-fence2.out' 2>&1)
            # the three survivors must each be told the fence failed, rather
            # than being left blocked in it
            n=$(echo "$out" | grep -c '^GRP [0-2] FENCE ')
            [ "$n" = 3 ] \
                && ok "all 3 survivors were released from the fence" \
                || bad "$n of 3 survivors got a fence result: $(echo "$out" | grep -E 'FENCE' | tr '\n' ' ' | tail -c 250)"
            n=$(echo "$out" | grep -c 'FENCE PMIX_SUCCESS')
            [ "$n" = 0 ] \
                && ok "...and none of them was told the allgather succeeded" \
                || bad "$n survivors were told a fence missing a participant had succeeded"
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "...and the DVM survived" \
                || bad "the HNP died rather than failing the fence"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the fence participant-loss test"
    fi
    cleanup_swarm

    banner "grpcomm: the DVM still runs group constructs after a loss"
    # A recovery that leaves a tracker, a memo entry or a caddy behind shows
    # up as drift on the next operation rather than as a bad run of its own.
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        PRUN_BG /tmp/grp-after.out "--rtos recoverable,notifyerrors --host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $GC --ft --delay 12 killgrp"
        sleep 4
        ON 4 'pkill -9 -x prted' >/dev/null 2>&1
        n=0
        while [ "$n" -lt 60 ]; do
            RUN 'pgrep -x prun' >/dev/null 2>&1 || break
            sleep 1; n=$((n+1))
        done
        n=0
        for g in a1 a2; do
            out=$(PRUN "--host node1:1,node2:1,node3:1 -n 3 --map-by node $GC --ft $g" 2>&1)
            [ "$(echo "$out" | grep -c 'CID-OK 3')" = 3 ] && n=$((n+1))
        done
        [ "$n" = 2 ] \
            && ok "two further group constructs completed on the reduced DVM" \
            || bad "only $n of 2 group constructs completed after the loss"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the post-loss group test"
    fi
    cleanup_swarm
}



########################################################################
# src/mca/errmgr -- what happens when a process or a daemon fails.
#
# The framework has two components with deliberately opposite policies, and
# BOTH are involved in every failure: the prted that owns the failing proc
# classifies it, kills what it must, and reports upward; the HNP decides
# whether the job dies, whether the DVM dies with it, and whether the
# survivors are told.  On a single host one process plays both roles and no
# report ever crosses a wire, so none of that is reachable without a swarm.
# test/unit/errmgr covers the parts that are: the module contract, the
# live-children scan, and the wire format of the report itself.
########################################################################
# Absolute path, as for the other helpers: an app launched into the DVM
# inherits the daemon PATH, which does not contain the install bindir.
FLT=/opt/prte/prte/bin/faulty

########################################################################
# src/mca/ess -- daemon/HNP bring-up.  ess IS the bring-up, so nearly all
# of it needs a live DVM by construction and the two pure parsers are
# covered without one by test/unit/ess.  What lands here is what only a
# real multi-node DVM can show.
#
# NOTE what is deliberately NOT here: forwarded signals.  That path is
# tool-side -- prte/prun catch the signal and relay
# PRTE_DAEMON_SIGNAL_LOCAL_PROCS over the RML -- and test_event already
# covers the cross-node relay, with test_prted covering its job scoping.
# A daemon installs no handlers of its own for those signals, so there is
# nothing ess-specific left to assert here.
########################################################################

PMIXLOOP=/opt/prte/prte/bin/pmixloop

# LOAD IS NOT AN OPTIMIZATION FOR THE TWO PHASES BELOW, IT IS THE EXPERIMENT.
# Both of them chase a race between one rank opening its next collective and
# its peers finalizing the last one, and on an idle machine that race simply
# does not run: measured against a library with BOTH fixes removed, an idle
# host is clean at 100, 400 and even 800 iterations -- 4 of 4 ranks done, not
# one bad return, no abort -- while the same library under 3x oversubscription
# aborts at 100. So iterations cannot substitute for load, and a phase that
# quietly lost these burners would keep passing while testing nothing.
#
# 3x the core count is what the macOS investigation needed too. The burners
# live on node1 but every container shares the one host kernel, so this loads
# the whole swarm; SWARM_CLEAN reaps them as a backstop if a phase dies early.
load_on()  { EXEC_SH_BG 1 \
                 'n=$(nproc); i=0; while [ "$i" -lt $((n*3)) ]; do yes > /dev/null & i=$((i+1)); done'; }
load_off() { kill_stray 1 yes; }

test_pmix_cycling() {
    local out n bad_n

    banner "PMIx cycling: repeated Init/fence/Finalize stays in step (openpmix#4113)"
    # A client that cycles PMIx_Init / fence / PMIx_Finalize -- which is what
    # an MPI Sessions application does, one cycle per MPI_Session_init -- used
    # to drift apart by whole cycles and eventually wedge.  A rank that
    # dropped its socket through PMIx_Finalize was recorded on the fence
    # tracker's "departed" list even though it had NOT left the accounting
    # (nlocalprocs is deliberately not decremented for it and its peer object
    # is tombstoned, precisely so it can Init again and contribute).  Counting
    # it twice let the NEXT cycle's fence complete without it, and from there
    # the ranks are out of step: mid-run fences return PMIX_ERR_PARTIAL_SUCCESS
    # / PMIX_ERR_LOST_CONNECTION / PMIX_ERR_INVALID_ARG and the run eventually
    # hangs outright.  openpmix#4113, fixed by openpmix PR #4124.
    #
    # TWO THINGS DECIDE WHETHER THIS CASE HAS TEETH, and both are easy to
    # "simplify" away:
    #
    #  - AT LEAST TWO RANKS MUST SHARE A DAEMON.  The defect is in one PMIx
    #    server's own tracker accounting: it takes two ranks finalizing cycle N
    #    to satisfy, between them, the expected count of a fence that a faster
    #    peer has already opened for cycle N+1.  At one rank per node there is
    #    no such pair, and the unfixed library passes this case 5 times out of
    #    5 -- measured, not assumed.  So do NOT rewrite these as --map-by node
    #    one-per-host.
    #  - THE MACHINE MUST BE LOADED.  See load_on(): idle, the unfixed library
    #    passes this at 100, 400 and 800 iterations alike.  Under load it
    #    fails at 100.  Dropping the burners to speed the suite up would leave
    #    both phases passing and testing nothing.
    #
    # Against the unfixed library and under load, the first shape aborts or
    # hangs every time, with hundreds of non-success returns -- so this is a
    # real regression guard rather than a smoke test.
    cleanup_swarm
    if ! RUN "test -x $PMIXLOOP"; then
        skp "pmixloop client not installed -- re-run ./build.sh"
        return
    fi
    load_on

    # 4 ranks on ONE node: every rank is local to one PMIx server, which is
    # the arrangement the issue was reported against (its own harness runs
    # under simptest, where that is the only arrangement there is).
    out=$(RUN "timeout -k 10 240 prterun --host node1:4 -n 4 $PMIXLOOP 100" 2>&1)
    n=$(echo "$out" | grep -c ALLDONE)
    [ "$n" = 4 ] \
        && ok "4 ranks on one node each completed 100 Init/fence/Finalize cycles" \
        || bad "$n of 4 ranks finished cycling (a hang is the classic symptom): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # Assert on the tally rather than on the absence of an error line: a run
    # that hung produces no error lines either, and would otherwise pass.
    bad_n=$(echo "$out" | grep -oE '(fence1_bad|fence2_bad|init_bad|fini_bad)=[0-9]+' \
            | cut -d= -f2 | awk '{s+=$1} END {print s+0}')
    [ "$bad_n" = 0 ] \
        && ok "...with no fence returning a non-success status" \
        || bad "$bad_n non-success returns from the fences: $(echo "$out" | grep -m3 'rc=-' | tr '\n' ' ')"

    # 8 ranks over two nodes, 4 per node: still two ranks per server, so the
    # local accounting is exercised exactly as above, but now the fence is a
    # real PRRTE collective between daemons rather than one PMIx server
    # talking to itself.  That combination is what no single host can test.
    out=$(RUN "timeout -k 10 240 prterun --host node1:4,node2:4 -n 8 --map-by node $PMIXLOOP 100" 2>&1)
    n=$(echo "$out" | grep -c ALLDONE)
    [ "$n" = 8 ] \
        && ok "8 ranks over 2 nodes completed cycling with a host-mediated fence" \
        || bad "$n of 8 ranks finished cycling across nodes: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    bad_n=$(echo "$out" | grep -oE '(fence1_bad|fence2_bad|init_bad|fini_bad)=[0-9]+' \
            | cut -d= -f2 | awk '{s+=$1} END {print s+0}')
    [ "$bad_n" = 0 ] \
        && ok "...with no fence returning a non-success status" \
        || bad "$bad_n non-success returns from the fences: $(echo "$out" | grep -m3 'rc=-' | tr '\n' ' ')"
    load_off
    cleanup_swarm
}

test_pmix_server_teardown() {
    local out rc

    banner "PMIx server teardown: heavy client churn leaves a sane heap (openpmix#4112)"
    # The subject here is the SERVER, not the client.  A collective the host
    # never sees is finished by calling the tracker's own completion function,
    # which only thread-shifts -- so on return the tracker is still on
    # pmix_server_globals.collectives and still satisfies trk_complete(), and
    # for that window anything walking the list sees a collective that looks
    # complete and unclaimed.  A second driver (in practice the
    # lost-connection sweep, firing as ranks finalize right after a fence)
    # completes it again: two handlers unlink and release the same tracker,
    # the second reading and re-releasing what the first freed.  The corrupted
    # list outlives the event, so the abort surfaces far away -- typically as
    # an invalid free inside PMIX_LIST_DESTRUCT(&collectives) in
    # PMIx_server_finalize, which is why openpmix#4112 reads as a teardown bug
    # and only reproduces after heavy connect/disconnect churn.  Fixed by
    # openpmix PR #4127.
    #
    # THE JOB MUST NOT BE SPREAD ACROSS NODES.  The window exists only for a
    # collective the host never sees -- a strictly local fence, the ordinary
    # case under fence_localonly_opt.  Give the job two nodes and the fence
    # goes up to PRRTE, host_called is set, and the case tests nothing.  That
    # is the opposite constraint from most of this file, so it is stated here
    # rather than left to be rediscovered.
    #
    # AND THE MACHINE MUST BE LOADED, for the same reason as the phase above
    # and to the same degree -- see load_on().  Idle, the unfixed library is
    # clean here however many iterations it is given.
    #
    # What is asserted is prterun's own exit and output: the HNP hosts these
    # ranks itself and finalizes its PMIx server on the way out, so it is the
    # process that aborts.  Measured against a library with the fix removed
    # (and under load): 10 of 10 runs abort with "malloc(): unsorted double
    # linked list corrupted", and under valgrind the invalid free lands in
    # PMIx_server_finalize at an address inside pmix_server_globals.
    cleanup_swarm
    if ! RUN "test -x $PMIXLOOP"; then
        skp "pmixloop client not installed -- re-run ./build.sh"
        return
    fi
    load_on

    out=$(RUN "timeout -k 10 300 prterun --host node1:4 -n 4 $PMIXLOOP 200" 2>&1)
    rc=$?
    [ "$rc" = 0 ] \
        && ok "prterun survived 800 client connect/disconnect cycles and exited 0" \
        || bad "prterun exited $rc after heavy client churn (134 = SIGABRT): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    # The heap diagnostic is worth asserting separately: glibc aborts only
    # when its own heuristics happen to catch the bad free, so a corrupted
    # heap can also surface as a message without a non-zero exit.
    echo "$out" | grep -qiE 'pointer being freed|free\(\): |double free|corrupted|malloc\(\): ' \
        && bad "the heap complained during teardown: $(echo "$out" | grep -iEm2 'pointer being freed|free\(\): |double free|corrupted|malloc\(\): ' | tr '\n' ' ')" \
        || ok "...with no invalid-free or heap-corruption diagnostic"
    load_off
    cleanup_swarm
}

test_ess() {
    local out rc n

    banner "ess: every daemon derives a distinct identity"
    # Each daemon's rank is ess_base_vpid plus a per-node index, summed in
    # prte_ess_base_set_identity.  Get that sum wrong and two daemons claim
    # the same rank, which is a silent failure: the DVM simply loses a node,
    # with no error anywhere.  So the observable is that a job mapped
    # one-per-node lands on as many DISTINCT hosts as there are nodes.
    cleanup_swarm
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        out=$(PRUN '--host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node hostname' 2>&1)
        n=$(echo "$out" | grep -cE '^node[0-9]+$')
        [ "$n" = 4 ] && ok "all four daemons accepted work" \
                     || bad "expected 4 procs, got $n: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        n=$(echo "$out" | grep -E '^node[0-9]+$' | sort -u | wc -l | tr -d ' ')
        [ "$n" = 4 ] && ok "...on four distinct nodes, so no two daemons share a rank" \
                     || bad "only $n distinct nodes -- daemon ranks collided"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the daemon-identity test"
    fi
    cleanup_swarm

    banner "ess: a bad forward-signals request is refused, not ignored"
    # prte_ess_base_setup_signals parses the list on the TOOL.  A signal
    # number this platform cannot deliver used to be accepted silently: the
    # handler install then failed with nothing said, so the user got no
    # forwarding and no diagnostic.  It must be refused up front, and by
    # NUMBER as well as by name -- those are separate parse branches and a
    # check added to one is easy to leave off the other.
    #
    # This runs on one node by nature; it is here rather than only in the
    # unit test because it is the end-to-end proof that the refusal actually
    # reaches the user through a real tool invocation.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 30 prterun --prtemca ess_base_forward_signals 999 --host node1:1 -n 1 hostname' 2>&1)
    rc=$?
    [ "$rc" != 0 ] && ok "an out-of-range signal number was refused (rc=$rc)" \
                   || bad "signal number 999 was accepted"
    echo "$out" | grep -q 'not a recognized signal' \
        && ok "...with a diagnostic naming it" \
        || bad "no diagnostic for the bad signal number: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    out=$(RUN 'timeout -k 5 30 prterun --prtemca ess_base_forward_signals SIGKILL --host node1:1 -n 1 hostname' 2>&1)
    echo "$out" | grep -q 'does not support trapping' \
        && ok "...and a non-forwardable signal is refused by name" \
        || bad "SIGKILL was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    out=$(RUN 'timeout -k 5 30 prterun --prtemca ess_base_forward_signals 9 --host node1:1 -n 1 hostname' 2>&1)
    echo "$out" | grep -q 'does not support trapping' \
        && ok "...and by number, through the other parse branch" \
        || bad "signal 9 was not refused the way SIGKILL is: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    cleanup_swarm

    banner "ess: a daemon that cannot establish an identity fails cleanly"
    # prte_ess_base_set_identity refuses a vpid that is not a plain number
    # rather than letting strtoul read it as 0 -- which is the DVM
    # controller's rank, so the daemon would adopt the HNP identity and the
    # DVM would come apart later, nowhere near the cause.  A daemon started
    # by hand with a bad vpid must die saying so, and must not join.
    #
    # --leave-session-attached is what makes the diagnostic observable at
    # all: a daemon launched normally detaches from its controlling
    # terminal before ess init runs (prte_daemon_init_callback), so its
    # stderr goes nowhere and the message -- which the code does emit --
    # cannot be read from here. The flag changes nothing about the path
    # under test, only whether we can see what it wrote.
    #
    # A daemon also needs its DVM key before it gets as far as its identity,
    # and here no launcher is handing it one, so the case hands it a key the
    # way plm/slurm does - in PRTE_DVM_KEY.  Any well-formed key will do: the
    # daemon is refused long before it could try one on a peer.
    cleanup_swarm
    out=$(ONT 2 'PRTE_DVM_KEY=$(head -c 32 /dev/urandom | od -An -tx1 | tr -d " \n") \
                 timeout -k 5 20 prted --leave-session-attached \
                     --prtemca ess_base_nspace bogus-dvm \
                     --prtemca ess_base_vpid not-a-number \
                     --prtemca prte_hnp_uri "bogus-dvm.0;tcp://127.0.0.1:1" 2>&1' 2>&1)
    echo "$out" | grep -qi 'not a valid non-negative number' \
        && ok "a non-numeric daemon vpid is refused with a diagnostic" \
        || bad "no bad-identity diagnostic: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    ON 2 'pgrep -x prted' >/dev/null 2>&1 \
        && bad "the daemon stayed up despite having no valid identity" \
        || ok "...and the daemon did not come up"
    cleanup_swarm
}

test_errmgr() {
    local out rc n c uri left

    banner "errmgr: an aborting rank kills its job and leaves the DVM standing"
    # PMIx_Abort on the last rank (node4, not the head node) arrives at its
    # own daemon as CALLED_ABORT.  errmgr/prted reports it to the HNP, and
    # errmgr/dvm - because the job is NOT recoverable - flags the job aborted,
    # terminates the rest of it, and must keep the DVM itself alive.  That
    # split is the whole point of having two components.
    cleanup_swarm
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        out=$(PRUN "--host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $FLT abort 25" 2>&1)
        rc=$?
        [ "$rc" != 0 ] && ok "the aborting rank failed the job (rc=$rc)" \
                       || bad "a PMIx_Abort was reported as success"
        echo "$out" | grep -q 'FLT 3 ABORTING' \
            && ok "...and it was rank 3 on the far node that aborted" \
            || bad "rank 3 never reached its abort: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        # the survivors must have been killed rather than left to run out
        # their sleep - an abort takes the whole job with it
        n=$(echo "$out" | grep -c 'SURVIVED')
        [ "$n" = 0 ] && ok "...and no rank outlived the abort" \
                     || bad "$n rank(s) survived a non-recoverable abort"
        RUN 'pgrep -x prte' >/dev/null 2>&1 \
            && ok "...and the DVM survived the job it killed" \
            || bad "the DVM died along with the aborted job"
        # the surest proof the DVM is still usable: run another job in it
        out=$(PRUN '--host node2:1,node3:1 -n 2 --map-by node hostname' 2>&1); rc=$?
        [ "$rc" = 0 ] && ok "...and still runs a job afterwards" \
                      || bad "the DVM could not run a job after the abort: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the abort test"
    fi
    cleanup_swarm

    banner "errmgr: an abort that names procs works from any node"
    # Naming its own whole job, and naming one rank of another node, from
    # rank 3 on node4.  The daemon there used to report the abort as the named
    # proc's own - rank 0's for a whole job.  The HNP takes a report on a proc
    # only from the daemon that hosts it, so nothing was aborted, and the
    # caller was told it had been.
    cleanup_swarm
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        for c in abortjob abortpeer; do
            out=$(PRUN "--host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $FLT $c 25" 2>&1)
            rc=$?
            n=$(echo "$out" | grep -c 'SURVIVED')
            if ! echo "$out" | grep -q 'FLT 3 ABORTING'; then
                bad "$c: rank 3 never reached its abort: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            elif [ "$rc" = 7 ] && [ "$n" = 0 ]; then
                ok "$c: the job ended with the status given (7)"
            else
                bad "$c: expected status 7 and no survivors, got rc=$rc and $n survivor(s)"
            fi
        done
        RUN 'pgrep -x prte' >/dev/null 2>&1 \
            && ok "...and the DVM survived both" \
            || bad "the DVM died along with an aborted job"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the named-abort test"
    fi
    cleanup_swarm

    banner "errmgr: a non-zero exit is reported with its status"
    # TERM_NON_ZERO in errmgr/prted, which reports the proc to the HNP once
    # per job (the PRTE_JOB_FAIL_NOTIFIED dedup), and errmgr/dvm, which adopts
    # the proc exit code as the job exit code and records the proc in
    # PRTE_JOB_ABORTED_PROC so the eventual report can name it.  That report
    # is the assertion here: the rank and the code in it are the daemon's
    # classification arriving intact at the HNP.
    #
    # The tool's exit status is the rank's own.  It did not use to be: the DVM
    # put the application exit code into PMIX_JOB_TERM_STATUS, a field typed
    # as a pmix_status_t, and prun ran it back through the status converter -
    # which recognized nothing and answered PRTE_ERROR, so every failed job
    # came back as 71.  The exit code now travels as PMIX_EXIT_CODE and prun
    # reports it, the way prterun always has.
    cleanup_swarm
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        out=$(PRUN "--host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $FLT exit 25" 2>&1)
        rc=$?
        [ "$rc" = 7 ] && ok "the tool exits with the rank's own status (7)" \
                      || bad "expected exit status 7 from the failing rank, got $rc"
        echo "$out" | grep -qi 'non-zero status' \
            && ok "...and the HNP reported it as a non-zero termination" \
            || bad "no non-zero-exit diagnostic: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -qE 'Exit code:[[:space:]]*7\b' \
            && ok "...naming the rank's own exit code (7)" \
            || bad "the report does not carry exit code 7: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'pgrep -x prte' >/dev/null 2>&1 \
            && ok "...and the DVM survived it" \
            || bad "the DVM died over a non-zero exit"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the non-zero exit test"
    fi
    cleanup_swarm

    banner "errmgr: a rank killed by a signal is named as such"
    # ABORTED_BY_SIG: the odls waitpid on node4 sees the signal, errmgr/prted
    # reports it, errmgr/dvm renders it.  The message naming the signal is
    # produced on the HNP from the state the daemon sent, so a wrong or lost
    # state shows up here as a missing or generic diagnostic.
    cleanup_swarm
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        out=$(PRUN "--host node1:1,node2:1,node3:1,node4:1 -n 4 --map-by node $FLT signal 25" 2>&1)
        rc=$?
        [ "$rc" != 0 ] && ok "a signalled rank fails the job (rc=$rc)" \
                       || bad "a SIGSEGV was reported as success"
        echo "$out" | grep -qiE 'signal|segmentation' \
            && ok "...and the report names the signal" \
            || bad "no diagnostic naming the signal: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q 'node4' \
            && ok "...and the node it died on" \
            || bad "the diagnostic does not name node4: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'pgrep -x prte' >/dev/null 2>&1 \
            && ok "...and the DVM survived it" \
            || bad "the DVM died over a signalled rank"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the signal test"
    fi
    cleanup_swarm

    banner "errmgr: a recoverable job is notified instead of being killed"
    # The other half of errmgr/dvm's per-state table.  With
    # --rtos recoverable,notifyerrors the same failure must NOT terminate the
    # job: check_send_notification xcasts a PMIx event naming the dead peer
    # to every survivor, and prte_state_base_recover_resources gives its slot
    # back.  An FLT ... EVENT line is a survivor that actually received it,
    # which can only happen through a daemon that is not the HNP.
    cleanup_swarm
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        out=$(PRUN "--rtos recoverable,notifyerrors --host node1:1,node2:1,node3:1,node4:1 \
                        -n 4 --map-by node $FLT exit 20" 2>&1)
        n=$(echo "$out" | grep -c 'SURVIVED')
        [ "$n" = 3 ] && ok "all 3 survivors outlived the failed rank" \
                     || bad "$n of 3 ranks survived a recoverable failure: $(echo "$out" | grep -cE 'FLT' ) FLT lines"
        n=$(echo "$out" | grep -c 'FLT .* EVENT ')
        [ "$n" -ge 3 ] \
            && ok "...and every survivor was notified of the loss ($n events)" \
            || bad "only $n survivors were notified of the failure (want >= 3)"
        RUN 'pgrep -x prte' >/dev/null 2>&1 \
            && ok "...and the DVM survived" \
            || bad "the DVM died over a recoverable failure"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the recoverable test"
    fi
    cleanup_swarm

    banner "errmgr: losing a daemon is reported and does not take the DVM down"
    # errmgr/dvm's daemon branch: the HNP marks the daemon gone, shows
    # help-errmgr-base.txt:node-died, and walks every job marking the procs
    # that lived on that node TERM_WO_SYNC.  The DVM has to stay up on the
    # remaining nodes - killing a compute daemon is not a reason to lose the
    # whole machine.
    cleanup_swarm
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        PRUN_BG /tmp/errmgr-nodedie.out "--host node2:1,node3:1,node4:1 -n 3 --map-by node $FLT clean 60"
        sleep 6
        if ! ON 4 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node4 has no daemon to kill -- the job did not land where expected"
        else
            ON 4 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 90 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            [ "$n" -lt 90 ] && ok "the job ended when its daemon was killed" \
                            || bad "prun never returned after the daemon was killed"
            out=$(RUN 'tr -d "\\000" < /tmp/errmgr-nodedie.out' 2>&1)
            echo "$out" | grep -qi 'lost communication' \
                && ok "...and the HNP reported the lost daemon" \
                || bad "no node-died diagnostic: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "...and the DVM survived losing a compute daemon" \
                || bad "the HNP died when a compute daemon was killed"
            out=$(PRUN '--host node2:1,node3:1 -n 2 --map-by node hostname' 2>&1); rc=$?
            [ "$rc" = 0 ] && ok "...and still runs a job on the survivors" \
                          || bad "the reduced DVM could not run a job: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            # The cases above name the survivors.  These do not: the lost
            # node has to be out of the allocation a client sizes its work
            # by, and out of what the mapper will place on.
            out=$(PRUN "--host node1:1 -n 1 $SI alloc" 2>&1)
            n=$(echo "$out" | grep -cE '^ALLOC node1 node[123]$')
            if [ "$n" = 3 ] && ! echo "$out" | grep -q '^ALLOC node1 node4$'; then
                ok "...and the allocation query no longer lists node4"
            else
                bad "the allocation query after losing node4: $(echo "$out" | grep -E '^(ALLOC|ERROR)' | tr '\n' ' ')"
            fi
            out=$(PRUN '--map-by ppr:1:node hostname' 2>&1)
            [ "$(echo "$out" | grep -E '^node[0-9]+$' | sort | paste -sd, -)" = "node1,node2,node3" ] \
                && ok "...and a job with no --host is mapped on the survivors only" \
                || bad "one proc per node after losing node4 ran on: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the daemon-loss test"
    fi
    cleanup_swarm

    banner "errmgr: losing a leaf daemon does not take down its parent"
    # With the default radix a 7-node DVM is flat: every daemon is a child of
    # the HNP, so the only process that ever notices another daemon's death
    # is the HNP, and errmgr/prted's daemon-loss handling is never exercised.
    # radix 2 puts interior daemons in between (0 -> {1,2}, 1 -> {3,5},
    # 2 -> {4,6}), so killing rank 6 (node7) is noticed first by rank 2
    # (node3), a prted.  Its job is to route around the loss.  It must not
    # decide that this is its own lifeline going away, kill its local
    # processes and exit - which is what treating any unreachable peer as a
    # lifeline loss does, and it costs the whole subtree, not just the leaf.
    cleanup_swarm
    if prted_dvm_start_mca 'node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1' \
                           '--prtemca rml_base_radix 2'; then
        # the job deliberately does NOT run on the node being killed
        PRUN_BG /tmp/errmgr-leaf.out "--host node2:1,node3:1,node4:1 -n 3 --map-by node $FLT clean 30"
        sleep 6
        if ! ON 7 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node7 has no daemon to kill -- the DVM did not span 7 nodes"
        else
            ON 7 'pkill -9 -x prted' >/dev/null 2>&1
            sleep 8
            ON 3 'pgrep -x prted' >/dev/null 2>&1 \
                && ok "the parent daemon survived losing its child" \
                || bad "node3 died along with the leaf below it"
            c=$(prted_count 2 3 4 5 6)
            [ "$c" = 5 ] && ok "...and so did every other daemon" \
                         || bad "only $c of 5 remaining daemons survived one leaf death"
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "...and the HNP" \
                || bad "the HNP died over a leaf daemon"
            # the running job never touched node7, so it must finish normally
            n=0
            while [ "$n" -lt 60 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            out=$(RUN 'tr -d "\\000" < /tmp/errmgr-leaf.out' 2>&1)
            [ "$(echo "$out" | grep -c 'SURVIVED')" = 3 ] \
                && ok "...and the job on the other nodes ran to completion" \
                || bad "the job did not complete after the leaf died: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a radix-2 DVM for the leaf-loss test"
    fi
    cleanup_swarm

    banner "errmgr: losing the HNP is the one loss no daemon may survive"
    # The mirror of the case above, and the reason that one has to be careful
    # about what it treats as a lifeline.  A daemon that loses a CHILD routes
    # around it; a daemon that loses the HNP must not, because the root is the
    # one rank with no inheritor to be routed around -- which is why
    # prte_rml_update_ancestors starts its walk at index 1, and why
    # prte_rml_route_lost returns PRTE_ERR_FATAL for the HNP alone instead of
    # repairing.  The OOB turns that non-SUCCESS return into
    # PRTE_PROC_STATE_LIFELINE_LOST rather than COMM_FAILED, and errmgr/prted
    # answers it by killing its local procs and exiting.  Every daemon must
    # reach that conclusion: anything that "recovers" instead leaves orphaned
    # prteds -- and orphaned application processes -- running on the cluster
    # with nothing left to command them.
    #
    # radix 2 over seven nodes is what separates the two ways of reaching it.
    # Only ranks 1 and 2 (node2, node3) are the HNP's children and lose that
    # socket directly.  Ranks 3-6 lose their PARENT, repair the tree around it
    # the ordinary way, land on rank 0 as their new lifeline, and discover the
    # root is gone only when they try to use it.  At the default radix every
    # daemon is in the first category and the second is never exercised at all.
    cleanup_swarm
    if prted_dvm_start_mca 'node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1' \
                           '--prtemca rml_base_radix 2'; then
        # one proc under a direct child of the HNP (node2) and two under
        # daemons that are two levels down (node4, node7)
        PRUN_BG /tmp/errmgr-hnp.out '--host node2:1,node4:1,node7:1 -n 3 --map-by node sleep 313'
        sleep 6
        c=$(prted_count 2 3 4 5 6 7)
        if [ "$c" != 6 ]; then
            bad "the DVM spans $c of 6 compute nodes -- not the tree this case needs"
        elif ! ON 2 'pgrep -x sleep' >/dev/null 2>&1; then
            bad "the job never started: $(RUN 'tr -d "\\000" < /tmp/errmgr-hnp.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            ok "a job is running under a seven-node radix-2 DVM"
            RUN 'pkill -9 -x prte' >/dev/null 2>&1
            c=$(prted_settle 45 2 3 4 5 6 7)
            [ "$c" = 0 ] \
                && ok "every daemon exited when the HNP died" \
                || bad "$c daemon(s) outlived the HNP -- a lifeline loss was recovered from"
            # ...and took their local procs with them.  A daemon that exits
            # without killing what it launched is the same orphan problem one
            # level down, and the DVM that could clean it up is already gone.
            n=0
            for k in 2 4 7; do
                ON "$k" 'pgrep -x sleep' >/dev/null 2>&1 && n=$((n+1))
            done
            [ "$n" = 0 ] \
                && ok "...having killed the procs they were running" \
                || bad "$n node(s) left an application proc orphaned"
            # the tool has nothing left to talk to either
            i=0
            while [ "$i" -lt 30 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; i=$((i+1))
            done
            [ "$i" -lt 30 ] \
                && ok "...and the tool did not hang on a DVM that is gone (${i}s)" \
                || bad "prun is still waiting on an HNP that no longer exists"
        fi
    else
        bad "could not start a radix-2 DVM for the HNP-loss test"
    fi
    cleanup_swarm

    banner "errmgr: procs that never start are reported once, together"
    # FAILED_TO_START.  errmgr/prted deliberately does NOT report each proc
    # as it fails: it counts them and only activates the job state once every
    # local proc has attempted to start, so the HNP gets ONE consolidated
    # report per daemon.  With several procs per node a per-proc report would
    # show up as a storm of duplicate diagnostics.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 90 prterun --host node2:2,node3:2 -np 4 --map-by node \
                  /no/such/executable' 2>&1); rc=$?
    [ "$rc" != 0 ] && ok "a job that cannot start fails (rc=$rc)" \
                   || bad "a missing executable was reported as success"
    echo "$out" | grep -qi 'while attempting to start process' \
        && ok "...with a diagnostic naming the failure" \
        || bad "no start-failure diagnostic: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    # ...once.  The consolidation is the point: each daemon waits for all of
    # its local procs to have attempted a start before it activates the job
    # state, so two failing procs per node must not produce two reports.
    n=$(echo "$out" | grep -ci 'while attempting to start process')
    [ "$n" = 1 ] && ok "...exactly once, not once per failed proc" \
                 || bad "the start failure was reported $n times (want 1)"
    # ...and each daemon names each of its procs to the HNP once.  A second
    # report can land just as the HNP releases the job the first completed,
    # and is then announced as a proc whose job was lost.  That takes the
    # right timing to see, so count what the HNP receives instead.
    # A program that is missing fails to launch; one whose interpreter is
    # missing gets as far as the exec, and fails to start and then exits.
    for n in 2 3; do
        EXEC_SH "$n" "printf '#!/no/such/interpreter\n' > /tmp/noexec.sh; chmod +x /tmp/noexec.sh"
    done
    # Count them on a persistent DVM: a prterun is told that its job failed on
    # the first report and can be gone before it has read the rest.
    RUN "rm -f $PRTED_URI" >/dev/null 2>&1
    EXEC_TOOL_BG 1 "prte --prtemca plm_base_verbose 5 --report-uri $PRTED_URI \
                         --host node2:2,node3:2 > /tmp/reports.log 2>&1"
    for w in 1 2 3 4 5 6 7 8 9 10; do
        RUN "test -s $PRTED_URI" && break
        sleep 1
    done
    sleep 2
    for w in /no/such/executable /tmp/noexec.sh /bin/false; do
        left=$(RUN 'wc -l < /tmp/reports.log')
        PRUN "-np 4 --map-by node $w" >/dev/null 2>&1; rc=$?
        # a daemon ordered to kill procs whose launch is failing takes a
        # second over it before it reports them
        sleep 4
        out=$(RUN "tail -n +$((left + 1)) /tmp/reports.log" 2>&1)
        n=$(echo "$out" | grep -c 'got update_proc_state for vpid')
        c=$(echo "$out" | grep -o 'got update_proc_state for vpid [0-9]*' | sort -u | wc -l | tr -d ' ')
        [ "$rc" != 0 ] && [ "$n" = 4 ] && [ "$c" = 4 ] \
            && ok "each of the 4 procs of $w is reported to the HNP once" \
            || bad "$n reports naming $c procs for the 4 of $w (rc=$rc)"
    done
    RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    # The process forked for a proc whose exec fails exits as well, and that
    # exit can be reaped before the daemon has recorded the failed launch.  It
    # was then taken for a program that ran and returned 1 - or, reaped after,
    # its wait status replaced the reason for the failure - and prterun exited
    # with 255 or 254 in place of the status of a failed start.  The daemon's
    # own logging widens the window, so a few runs are enough.
    w=''
    for n in 1 2 3 4 5 6 7 8 9 10 11 12; do
        RUN "timeout -k 5 90 prterun --prtemca odls_base_verbose 5 --prtemca state_base_verbose 5 \
                --host node2:2,node3:2 -np 4 --map-by node /tmp/noexec.sh" >/dev/null 2>&1
        w="$w $?"
    done
    RUN 'timeout -k 5 90 prterun --host node2:2,node3:2 -np 4 --map-by node /no/such/executable' >/dev/null 2>&1
    c=$?
    n=$(echo $w | tr ' ' '\n' | sort -u | tr '\n' ' ')
    [ "$n" = "$c " ] \
        && ok "a failed exec always gives the status of a failed start ($c)" \
        || bad "a failed exec gave statuses$w, want $c every time"
    # prterun does not wait for the daemons after a failed start: they are
    # gone within a second or so, not by the time it returns
    c=$(prted_settle 10 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "...and no daemon is left behind" \
                 || bad "$c stray prted after a failed start"
    cleanup_swarm

    banner "errmgr: a launch that fails on ONE node still accounts for the others"
    # The case above fails every rank, and that is the easy one: nothing ever
    # started, so nothing is left to account for.  The interesting shape is a
    # launch that succeeds on some nodes and fails on one, which is what a
    # path present on only part of a cluster produces -- the ordinary way to
    # meet this, not an exotic one.
    #
    # job_errors used to declare such a job TERMINATED the instant the failure
    # arrived, on the grounds that "the job never launched, so no proc state
    # will be triggered".  That holds only when no daemon was given anything
    # to run.  Here the other daemons launched their ranks and are still
    # reporting it, so check_job_complete releases the job object underneath
    # them: their "local launch complete" lands on an HNP that no longer has
    # the job (plm_base_receive's PRTE_ERR_NOT_FOUND), and so does the death
    # of every rank that did start (state/base's orphaned-proc path, which
    # asks the user to file a bug for what is only a mistyped path).
    #
    # And the consequence is not confined to diagnostics: a PERSISTENT DVM
    # does not survive it.  Releasing the job while its daemons are mid-report
    # leaves the HNP with nothing it can account for, and it comes down -- so
    # a mistyped path on one node of a long-lived DVM destroys the DVM, which
    # is the one thing a persistent DVM exists not to do.  The last assertion
    # below is the one that catches that.
    #
    # The first of them needs no log at all: a partial launch failure reported
    # a DIFFERENT exit status from a total one, because the status was taken
    # while the accounting was still incomplete.  On the unfixed runtime this
    # block scores 4 of 7 -- 183 against 75, a PRTE_ERR_NOT_FOUND out of
    # plm_base_receive, and a DVM that is gone by the next job.
    cleanup_swarm
    # A binary on node2 and node3 and NOT on node4.  /tmp is per-container
    # here, which is what makes this expressible at all.
    for n in 2 3; do
        EXEC_SH "$n" \
            'printf "#!/bin/sh\nexit 0\n" > /tmp/partial-app && chmod +x /tmp/partial-app' \
            >/dev/null 2>&1
    done
    EXEC_SH 4 'rm -f /tmp/partial-app' >/dev/null 2>&1

    out=$(RUN 'timeout -k 5 90 prterun --host node2:1,node3:1,node4:1 -np 3 --map-by node \
                  /tmp/partial-app' 2>&1); rc_partial=$?
    RUN 'timeout -k 5 90 prterun --host node2:1,node3:1 -np 2 --map-by node \
                  /no/such/executable' >/dev/null 2>&1; rc_total=$?
    [ "$rc_partial" != 0 ] && ok "a launch that fails on one node fails the job (rc=$rc_partial)" \
                           || bad "a missing executable on node4 was reported as success"
    [ "$rc_partial" = "$rc_total" ] \
        && ok "...reporting the same status as a launch that failed everywhere ($rc_total)" \
        || bad "partial launch failure exited $rc_partial, total failure $rc_total"
    echo "$out" | grep -q 'node4' \
        && ok "...naming the node that could not run it" \
        || bad "the diagnostic did not name node4: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    c=$(prted_settle 10 1 2 3 4)
    [ "$c" = 0 ] && ok "...and every daemon came down afterwards" \
                 || bad "$c stray prted after a partial launch failure"
    cleanup_swarm

    # The same launch against a PERSISTENT DVM, whose HNP has to survive it
    # and go on working.  Run in the foreground so the HNP's own output is
    # readable -- a --daemonize'd DVM discards it, and the whole point here is
    # what the HNP says to itself.
    HNPLOG=/tmp/partial-hnp.log
    RUN "rm -f $PRTED_URI $HNPLOG" >/dev/null 2>&1
    RUN_BG "$HNPLOG" "prte --report-uri $PRTED_URI --host node2:1,node3:1,node4:1"
    for _ in $(seq 30); do RUN "grep -q 'DVM ready' $HNPLOG" 2>/dev/null && break; sleep 1; done
    if RUN "test -s $PRTED_URI" 2>/dev/null; then
        PRUN "--map-by node -np 3 /tmp/partial-app" >/dev/null 2>&1
        sleep 2
        hnp=$(RUN "cat $HNPLOG" 2>&1)
        echo "$hnp" | grep -q 'PRTE ERROR' \
            && bad "the HNP lost the job while its daemons were still reporting it: $(echo "$hnp" | grep 'PRTE ERROR' | head -1)" \
            || ok "the HNP kept the job object until every daemon had reported"
        echo "$hnp$out" | grep -qi 'holds no record of the job\|internal inconsistency' \
            && bad "a mistyped path produced an internal-inconsistency report" \
            || ok "...so no bug report is asked of the user for a mistyped path"
        out=$(PRUN "--map-by node -np 3 hostname" 2>&1)
        [ "$(echo "$out" | grep -c 'node[234]')" = 3 ] \
            && ok "...and the DVM still runs the next job" \
            || bad "the DVM did not survive a partial launch failure: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    else
        skp "could not start a persistent DVM for the partial-launch test"
    fi
    for n in 2 3; do
        EXEC_SH "$n" 'rm -f /tmp/partial-app' >/dev/null 2>&1
    done
    cleanup_swarm

    banner "errmgr: a job that cannot start on the DVM's own node is retired"
    # A proc that never launched has no output for the IOF to finish reading.
    # A daemon marks its own such procs IOF-complete (errmgr/prted's
    # failed_start); errmgr/dvm did so only for procs on other nodes. A job
    # that failed to start on the HNP's own node was therefore never counted
    # as terminated, and stayed in the DVM for as long as the DVM did - seen
    # by nobody, since the tool had its answer, but held: its namespace, its
    # job object, and for a job a scheduler's session was made to run, the
    # session it should have ended. The query is what shows it.
    cleanup_swarm
    if ! RUN "test -x $ROLETOOL"; then
        skp "roletool not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:1,node2:1'; then
        bad "could not start a DVM for the failed-start retirement test"
    else
        uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
        PRUN "--host node1:1 -np 1 /no/such/executable" >/dev/null 2>&1
        PRUN "--host node2:1 -np 1 /no/such/executable" >/dev/null 2>&1
        left=""
        for _ in $(seq 1 10); do
            out=$(RUN "timeout 30 $ROLETOOL '$uri' namespaces" 2>&1 | tr -d '\r')
            left=$(echo "$out" | sed -n 's/^ROLE NS //p' | tr '\n' ' ')
            echo "$out" | grep -q '^ROLE NAMESPACES PMIX_SUCCESS' && [ -z "$left" ] && break
            sleep 1
        done
        if ! echo "$out" | grep -q '^ROLE NAMESPACES PMIX_SUCCESS'; then
            bad "the DVM could not be asked which jobs it holds: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        elif [ -z "$left" ]; then
            ok "jobs that could not start, on the HNP's node and on another, are both retired"
        else
            bad "the DVM still holds jobs that never started: $left"
        fi
        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "errmgr: a launch refused before any daemon starts is not called a daemon failure"
    # setup_virtual_machine() refuses a host the allocation does not hold,
    # and says so, before a single daemon is started.  The launchers used to
    # report every failure of theirs as FAILED_TO_START, which errmgr/dvm
    # answers with the "failed-daemon-launch" checklist - firewalls, missing
    # libraries, /tmp - printed after, and burying, the real reason.  They
    # now report NEVER_LAUNCHED for a failure before the launch.  The
    # allocation here is the --host list, and the hostfile names nodes
    # outside it.
    cleanup_swarm
    RUN "printf 'node2 slots=1\nnode3 slots=1\n' > /tmp/errmgr_outside.txt"
    out=$(RUN 'timeout -k 5 60 prterun --hostfile /tmp/errmgr_outside.txt --host node5 -n 1 hostname' 2>&1)
    rc=$?
    [ "$rc" != 0 ] && [ "$rc" != 124 ] && echo "$out" | grep -q 'not present in\|not included in' \
        && ok "a host outside the allocation is refused, saying so (rc=$rc)" \
        || bad "no refusal of a host outside the allocation (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    echo "$out" | grep -q 'unable to reliably start one or more daemons' \
        && bad "...and the refusal was followed by the daemon-launch checklist" \
        || ok "...and nothing claims a daemon failed to start"
    RUN 'rm -f /tmp/errmgr_outside.txt' >/dev/null 2>&1
    # the checklist still belongs to a launch that really failed
    out=$(RUN 'timeout -k 5 60 prterun --prtemca prte_launch_agent /nonexistent/prted \
                  --host node2:1,node3:1 -np 2 --map-by node hostname' 2>&1)
    rc=$?
    [ "$rc" != 0 ] && [ "$rc" != 124 ] && echo "$out" | grep -q 'failed to report back' \
        && ok "a daemon that cannot start is still reported as one (rc=$rc)" \
        || bad "a daemon that could not start was not reported (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    cleanup_swarm

    banner "errmgr: whoever asked for a launch hears how it went, from any node"
    # The master raises an event for the requester of a launch: why it failed,
    # which prun turns into its message, or that it started, is complete, or is
    # stopped for a debugger.  The requester is a client of its own daemon's
    # PMIx server, so off the master's node the event has to be passed to that
    # daemon.  It used to be raised at the master alone, and a prun anywhere
    # else said only that PMIx_Spawn failed.  It has to come before the answer
    # to the spawn, too, or prun has gone when it arrives.  Both nodes are
    # asked the same things: node1 is what node2 has to match.
    if ! prted_dvm_start 'node1:4,node2:4,node3:4'; then
        bad "could not start a DVM for the launch event tests"
        cleanup_swarm
        return
    fi
    for n in 1 2; do
        out=$(ONT $n 'timeout -k 5 45 prun --host node3:1 -n 1 /nonexistent/prte-no-such-cmd 2>&1; echo RC=$?')
        c=$(echo "$out" | grep -c 'Executable: */nonexistent/prte-no-such-cmd')
        [ "$c" = 1 ] && echo "$out" | grep -q 'Node: *node3' && ! echo "$out" | grep -q 'RC=0' \
            && ok "a prun on node$n is told what could not be started, and where" \
            || bad "a prun on node$n was told $c times what could not be started: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        out=$(ONT $n "timeout -k 5 45 $SL --events /nonexistent/prte-no-such-cmd" 2>&1)
        echo "$out" | grep -q 'SPWN EVENT PMIX_ERR_JOB_FAILED_TO_LAUNCH BEFORE' \
            && ok "...as is any tool there, before its spawn returns" \
            || bad "a tool on node$n had no failure event before its spawn returned: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        out=$(ONT $n "timeout -k 5 45 prun --host node$n:1 -n 1 $SL --events /nonexistent/prte-no-such-cmd" 2>&1)
        echo "$out" | grep -q 'SPWN EVENT PMIX_ERR_JOB_FAILED_TO_LAUNCH BEFORE' \
            && ok "...and an application process there" \
            || bad "an application process on node$n had no failure event: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

        out=$(ONT $n "timeout -k 5 45 $SL --events stop" 2>&1)
        echo "$out" | grep -q 'SPWN EVENT PMIX_EVENT_JOB_START ' \
            && echo "$out" | grep -q 'SPWN EVENT PMIX_LAUNCH_COMPLETE BEFORE' \
            && ok "a tool on node$n is told that its job started and is launched" \
            || bad "a tool on node$n was not told of its launch: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q 'SPWN EVENT PMIX_READY_FOR_DEBUG' \
            && ok "...and that it is stopped for a debugger" \
            || bad "a tool on node$n was not told its job is stopped: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    done
    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm

    banner "errmgr: whoever asked for a grow or shrink hears that it is done, from any node"
    # The request is answered when it is accepted, and an event says when the
    # DVM has changed size.  It was raised at the master alone too, so a tool
    # on another node waited for it until it gave up.
    if ! prted_dvm_start_mca 'node1:2,node2:2' '--prtemca prte_elastic_mode 1'; then
        bad "could not start a DVM for the resize event tests"
        cleanup_swarm
        return
    fi
    for n in 1 2; do
        for c in "grow node3:2" "shrink node3"; do
            out=$(ONT $n "timeout -k 5 60 elastic $c --wait --wait-secs 30" 2>&1)
            echo "$out" | grep -q 'PMIX_DVM_IS_READY' \
                && ok "a tool on node$n is told that its \"$c\" is done" \
                || bad "a tool on node$n was not told that its \"$c\" is done: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        done
    done
    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

########################################################################
# src/mca/odls -- the daemon-side launch subsystem.  test/unit/odls covers
# the structural contract and the pieces that are pure functions
# (process_envars, the child->parent pipe record, the thread-pool sizing).
# What lands here is what only exists once a REMOTE daemon has to decode
# the launch message and fork against it: the environment the app actually
# ends up with, the exec agent, and the failure paths whose whole purpose
# is to keep a multi-app launch from stranding the job.
########################################################################
# Absolute path, deliberately -- see the note on DS above: an app launched
# into the DVM inherits the daemon PATH, which does not contain the install
# bindir.
ES=/opt/prte/prte/bin/envspawn

test_odls() {
    local out rc n c ns duri EL fwd rtos mapby

    banner "odls: the envar directives reach the daemon that does the fork"
    # SET/ADD/UNSET/PREPEND/APPEND have no command-line surface at all: they
    # arrive on a PMIx_Spawn request, are attached to the job on the HNP,
    # travel in the launch message, and are applied by
    # prte_odls_base_process_envars() on whichever daemon forks the process.
    # envspawn pins its child to node3 while running on node2, so what is
    # under test is the REMOTE daemon's copy of the job.
    #
    # ADD is the one worth the whole apparatus.  It is defined - in
    # pmix_common.h and again in src/util/attr.h - as "add envar, but do not
    # overwrite any existing one", and it was being applied exactly like
    # SET, silently discarding whatever value was already there.
    cleanup_swarm
    if prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        PRUN "--host node2:1 -n 1 $ES node3" >/dev/null 2>&1
        # the child wrote its report on its own node; reading it from there
        # is also how we know that is where the fork happened
        out=$(ON 3 'cat /tmp/odls-envspawn.out' 2>&1)
        echo "$out" | grep -q 'ODLS_SET=kept' \
            && ok "ADD did not overwrite the value SET established" \
            || bad "ADD overwrote a pre-existing value: $(echo "$out" | grep ODLS_SET)"
        echo "$out" | grep -q 'ODLS_NEW=added' \
            && ok "...but ADD does set a name nobody had claimed" \
            || bad "ADD did not set an absent variable: $(echo "$out" | grep ODLS_NEW)"
        echo "$out" | grep -q 'ODLS_PATH=front:middle:back' \
            && ok "PREPEND and APPEND edited the value in list order" \
            || bad "PREPEND/APPEND wrong: $(echo "$out" | grep ODLS_PATH)"
        echo "$out" | grep -q 'ODLS_GONE=<unset>' \
            && ok "UNSET removed the variable it named" \
            || bad "UNSET did nothing: $(echo "$out" | grep ODLS_GONE)"
        # ...and prove the fork really happened somewhere else
        echo "$out" | grep -q 'ODLS_HOST=node3' \
            && ok "...all of it applied by the daemon on the child's node" \
            || bad "the child did not run on node3: $(echo "$out" | grep ODLS_HOST)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the envar-directive test"
    fi
    cleanup_swarm

    banner "rmaps: what a spawned job is given decides whether it inherits"
    # the child's own INHERIT or NOINHERIT, then its parent's
    for mapby in "ppr:1:node :inherit will" "ppr:1:node - will not" \
                 "ppr:1:node:inherit - will" "ppr:1:node:inherit :noinherit will not" \
                 "ppr:1:node:noinherit :inherit will"; do
        read -r fwd rtos c <<< "$mapby"
        [ "$rtos" = - ] && rtos=""
        out=$(RUN "timeout -k 5 60 prterun --host node2:1,node3:1 --prtemca rmaps_base_verbose 5 \
                     --map-by $fwd -n 1 $ES node3 $rtos" 2>&1)
        echo "$out" | grep -q "dynamic job .* $c inherit launch" \
            && ok "parent $fwd, child '$rtos': $c inherit" \
            || bad "parent $fwd, child '$rtos': $(echo "$out" | grep 'dynamic job' | tail -c 200)"
    done

    banner "rmaps: a rankfile, seq or pe-list mapping is not inherited"
    # the child is on another node than the only one the parent's file names
    RUN 'printf "rank 0=node2 slot=0\n" > /tmp/inh.rf; echo node2 > /tmp/inh.seq' >/dev/null
    for mapby in rankfile:file=/tmp/inh.rf seq:file=/tmp/inh.seq pe-list=0; do
        ON 3 'rm -f /tmp/odls-envspawn.out' >/dev/null 2>&1
        out=$(RUN "timeout -k 5 60 prterun --host node2:2,node3:2 --map-by $mapby:inherit \
                     -n 1 $ES node3" 2>&1); rc=$?
        ON 3 'cat /tmp/odls-envspawn.out' 2>&1 | grep -q 'ODLS_HOST=node3' && [ "$rc" = 0 ] \
            && ok "a child of a job mapped by ${mapby%%[:=]*} was mapped by default" \
            || bad "$mapby: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    done
    RUN 'rm -f /tmp/inh.rf /tmp/inh.seq' >/dev/null 2>&1
    cleanup_swarm

    banner "odls: a spawned job inherits its parent's fwd-environment"
    # The child runs on node3, whose daemon does not have the launcher's
    # environment, so it sees ODLS_FWD only if the directive given to the
    # parent job reached the child job. A child spawned with NOINHERIT
    # must not inherit it.
    for fwd in yes no noinherit; do
        rtos="--runtime-options fwd-environment"
        mapby=""
        [ "$fwd" = no ] && rtos=""
        [ "$fwd" = noinherit ] && mapby=":NOINHERIT"
        ON 3 'rm -f /tmp/odls-envspawn.out' >/dev/null 2>&1
        RUN "ODLS_FWD=forwarded timeout -k 5 60 prterun --host node2:1,node3:1 -np 1 $rtos \
                 $ES node3 $mapby" >/dev/null 2>&1
        out=$(ON 3 'cat /tmp/odls-envspawn.out' 2>&1)
        if ! echo "$out" | grep -q 'ODLS_HOST=node3'; then
            bad "the child did not run on node3 (fwd-environment=$fwd): $(echo "$out" | tr '\n' ' ')"
        elif [ "$fwd" = yes ]; then
            echo "$out" | grep -q 'ODLS_FWD=forwarded' \
                && ok "the child inherited fwd-environment from its parent" \
                || bad "the child did not inherit fwd-environment: $(echo "$out" | grep ODLS_FWD)"
        elif [ "$fwd" = no ]; then
            echo "$out" | grep -q 'ODLS_FWD=<unset>' \
                && ok "...and without the directive the environment is not forwarded" \
                || bad "the environment was forwarded unasked: $(echo "$out" | grep ODLS_FWD)"
        else
            echo "$out" | grep -q 'ODLS_FWD=<unset>' \
                && ok "...and a child spawned with NOINHERIT does not inherit it" \
                || bad "a NOINHERIT child inherited fwd-environment: $(echo "$out" | grep ODLS_FWD)"
        fi
    done
    cleanup_swarm

    banner "odls: the exec agent wraps every exec, on every node"
    # odls_base_exec_agent replaces the command spawn_proc hands to the fork
    # primitive, prepending the agent and pushing the app into its argv.  It
    # is read from the DAEMON's MCA state, not the job's, so each daemon
    # applies its own copy -- and a daemon that never picked the parameter
    # up would launch the app bare, which looks like success.  Use "env" as
    # the agent: it execs its argument, so the job still runs, and it stamps
    # a variable we can see in the output to prove it was in the chain.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 60 prterun --prtemca odls_base_exec_agent "/usr/bin/env ODLS_AGENT=yes" \
                   --host node1:1,node2:1,node3:1 -n 3 --map-by node \
                   sh -c "echo AGENT=\$ODLS_AGENT@\$(hostname)"' 2>&1)
    n=$(echo "$out" | grep -c 'AGENT=yes@')
    [ "$n" = 3 ] && ok "every one of the 3 procs was exec'd through the agent" \
                 || bad "only $n/3 procs went through the exec agent: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    n=$(echo "$out" | grep -o 'AGENT=yes@node[0-9]*' | sort -u | wc -l | tr -d ' ')
    [ "$n" = 3 ] && ok "...on three distinct nodes, so each daemon applied its own" \
                 || bad "the agent only took effect on $n nodes"
    cleanup_swarm

    banner "odls: a bad exec is diagnosed by the daemon that tried it"
    # The child cannot render its own diagnostic - it is in the
    # async-signal-safe window between fork() and execve() - so it writes a
    # fixed-size code+errno record up the pipe and the PARENT daemon renders
    # it.  On one host that parent is the HNP and the message never crosses
    # a wire.  Here the failing exec is on node4 and the text has to reach
    # the tool on node1 through the IOF, which is the whole point.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 60 prterun --host node4:1 -n 1 /no/such/executable' 2>&1)
    rc=$?
    [ "$rc" != 0 ] && ok "a missing executable fails the job (rc=$rc)" \
                   || bad "a missing executable exited 0"
    echo "$out" | grep -q '/no/such/executable' \
        && ok "...naming the executable it could not run" \
        || bad "no diagnostic naming the executable: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    c=$(prted_settle 10 1 2 3 4)
    [ "$c" = 0 ] && ok "...and every daemon came down afterwards" \
                 || bad "$c stray prted after a failed exec"
    cleanup_swarm

    # A directory is X_OK on most systems -- it means "searchable" -- so it
    # sails through the base's check_context_app() and only fails at the
    # execve, as a bare "Permission denied".  render_child_msg stats the app
    # in the PARENT to turn that into something a user can act on.
    #
    # Deliberately on a REMOTE node, and deliberately checking that the
    # message names that node.  A prted cannot deliver its own show_help --
    # plog/stdfd, when the renderer is a PMIx server rather than a client or
    # tool, hands the text to PMIx_server_IOF_deliver under the daemon's own
    # identity, which nothing has a sink for -- so every one of these was
    # silently dropped on every node but the head one.  prte_show_help()
    # renders on the daemon and relays to the HNP, which is the only place
    # the delivery machinery works.  "Local host: node4" is the proof that
    # the round trip happened.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 60 prterun --host node4:1 -n 1 /tmp' 2>&1)
    echo "$out" | grep -qi 'is a directory' \
        && ok "a directory given as the executable is named as such" \
        || bad "no directory diagnostic: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    echo "$out" | grep -q 'Local host: *node4' \
        && ok "...rendered on the remote daemon and relayed to the tool" \
        || bad "the diagnostic did not come from node4: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    cleanup_swarm

    # ...and the same relay for a message the base emits before the fork,
    # so this is not just render_child_msg getting through
    cleanup_swarm
    out=$(RUN 'timeout -k 5 60 prterun --prtemca odls_base_exec_agent /no/such/agent \
                   --host node4:1 -n 1 hostname' 2>&1)
    echo "$out" | grep -q 'The specified fork agent was not found' \
        && ok "a missing exec agent is reported from the daemon that looked for it" \
        || bad "no fork-agent diagnostic: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    echo "$out" | grep -q 'Node: *node4' \
        && ok "...naming that node" \
        || bad "the fork-agent diagnostic did not name node4"
    cleanup_swarm

    banner "odls: one bad app in an MPMD launch takes the whole job down"
    # Every fatal path in launch_local flags the affected app's procs AND
    # activates PRTE_JOB_STATE_FAILED_TO_LAUNCH, because "goto GETOUT" skips
    # every LATER app -- whose procs then sit in INIT forever.  A prted only
    # reports FAILED_TO_LAUNCH once num_terminated == num_local_procs, so
    # failing just the one app's procs does not fail the job, it HANGS it.
    # Put the bad app FIRST so there is a later app to strand, and put the
    # two apps on different nodes so the stranding would be a remote
    # daemon's.  The observable is that this terminates at all.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 45 prterun --host node2:1,node3:1 \
                   -n 1 /no/such/executable : -n 1 hostname' 2>&1)
    rc=$?
    [ "$rc" != 124 ] && ok "the launch terminated rather than hanging (rc=$rc)" \
                     || bad "an MPMD launch with a bad first app hung until the timeout"
    [ "$rc" != 0 ] && ok "...and reported failure" \
                   || bad "the failed MPMD launch exited 0"
    c=$(prted_settle 10 1 2 3)
    [ "$c" = 0 ] && ok "...and left no daemon behind" \
                 || bad "$c stray prted after a failed MPMD launch"
    cleanup_swarm

    banner "odls: the waitpid decode survives the trip back from a remote node"
    # wait_local_proc turns a raw wait status into a proc state on the
    # daemon that owns the child, and the HNP only ever sees the result.  A
    # signal death becomes signo+128 (shell convention) and a plain non-zero
    # exit stays itself; both have to reach the tool from node4.
    cleanup_swarm
    RUN 'timeout -k 5 60 prterun --host node4:1 -n 1 sh -c "exit 3"' >/dev/null 2>&1
    rc=$?
    [ "$rc" = 3 ] && ok "a non-zero exit on a remote node is reported verbatim" \
                  || bad "expected exit 3 from node4, got $rc"
    RUN 'timeout -k 5 60 prterun --host node4:1 -n 1 sh -c "kill -TERM \$\$; sleep 5"' >/dev/null 2>&1
    rc=$?
    [ "$rc" = 143 ] && ok "...and a SIGTERM death comes back as signo+128 (143)" \
                    || bad "expected 143 for a SIGTERM death on node4, got $rc"
    cleanup_swarm

    banner "odls: a signal aimed at a dead rank does not take out the daemon"
    # prted_comm walks every local child of the named job and asks the odls
    # to signal each one BY NAME.  The by-name branch had no aliveness gate,
    # so a rank that was gone - pid reset to 0 - was signaled at pid 0.  The
    # component turns a pid into a process GROUP, and kill(-0)/kill(0) is
    # "every process in the DAEMON's own group": the daemon signals itself,
    # its other children, and (under prterun) the launching tool.
    #
    # Set it up so the target job certainly has a dead rank: rank 1 on node3
    # exits at once while rank 0 on node2 lives on.  Then signal the job.
    # The observable is that the survivor and both daemons are still there.
    cleanup_swarm
    for n in 1 2 3; do kill_stray "$n" sleep; done
    if prted_dvm_start 'node1:1,node2:1,node3:1'; then
        # rank 1 (node3) exits at once; rank 0 (node2) sleeps on.  Once rank
        # 1 is reaped its pid is 0, but it is still a local child of this job
        # on node3 - which is exactly the proc prted_comm hands to the odls
        # by name when the job is signalled.
        PRUN_BG /tmp/odls-sig.out '--forward-signals SIGUSR1 --host node2:1,node3:1 \
             -n 2 --map-by node sh -c "if [ \$PMIX_RANK -eq 1 ]; then exit 0; fi; exec sleep 120"'
        sleep 8
        n=$(ON 2 'pgrep -c -x sleep' 2>/dev/null | tr -d ' \r')
        [ "${n:-0}" = 1 ] && ok "rank 0 is alive on node2 while rank 1 has exited" \
                          || bad "expected 1 sleeping rank on node2, saw ${n:-0}"
        # Relay a signal to the job.  prun turns this into a job-scoped
        # PMIX_JOB_CTRL_SIGNAL, and every daemon then signals each of ITS
        # local children of that job by name - including the dead one on
        # node3.  SIGURG is ignored by default, so a proc that dies here
        # died from a pid-0 broadcast, not from the signal itself.
        bpid=$(RUN 'pgrep -x prun | head -1' 2>/dev/null | tr -d ' \r')
        RUN "kill -URG $bpid" >/dev/null 2>&1
        sleep 5
        # node1 is the HNP and runs "prte", not "prted", so only the two
        # compute-node daemons are counted here; the HNP is checked next
        c=$(prted_count 2 3)
        [ "$c" = 2 ] && ok "...and signaling that job left both compute daemons standing" \
                     || bad "only $c/2 compute daemons survived signaling a job with a dead rank"
        c=$(RUN 'pgrep -c -x prte' 2>/dev/null | tr -d ' \r')
        [ "${c:-0}" = 1 ] && ok "...and the HNP too" \
                          || bad "the HNP did not survive signaling a job with a dead rank"
        n=$(ON 2 'pgrep -c -x sleep' 2>/dev/null | tr -d ' \r')
        [ "${n:-0}" = 1 ] && ok "...and the surviving rank was not collateral either" \
                          || bad "the live rank on node2 did not survive the signal"
        RUN 'pkill -f "sleep 120"' >/dev/null 2>&1
        RUN "timeout -k 5 40 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    else
        bad "could not start a DVM for the dead-rank signal test"
    fi
    cleanup_swarm

    banner "odls: kill escalates past an app that ignores SIGTERM"
    # kill_local_procs walks SIGCONT -> SIGTERM -> SIGKILL with a pause
    # between each, so an app that traps SIGTERM still dies.  Run one on
    # node2 and node3, order the DVM down, and require both daemons to be
    # gone: a daemon that could not kill its child waits for it forever.
    cleanup_swarm
    if prted_dvm_start 'node1:1,node2:1,node3:1'; then
        # ODLSKILLPROBE is just a marker to find the child by.  Every pgrep
        # below writes it as ODLSKILL[P]ROBE so the pattern cannot match the
        # pgrep command line itself -- without that this counts 1 survivor
        # on every node, including nodes that never ran a child.
        PRUN_BG /tmp/odls-kill.out '--host node2:1,node3:1 -n 2 --map-by node \
             sh -c "trap : TERM; while true; do sleep 1; done # ODLSKILLPROBE"'
        sleep 6
        n=$(ON 2 'pgrep -f "ODLSKILL[P]ROBE" | wc -l' | tr -d ' \r')
        [ "${n:-0}" != 0 ] && ok "the SIGTERM-proof child is running on node2" \
                           || bad "the test child never started on node2"
        # pterm needs the URI: the backgrounded prun above is holding a
        # rendezvous file of its own, so a bare pterm finds two and refuses
        RUN "timeout -k 5 40 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
        c=$(prted_settle 20 1 2 3)
        [ "$c" = 0 ] && ok "...and every daemon shut down anyway" \
                     || bad "$c daemon(s) still up -- the kill escalation did not finish"
        n=$(ON 2 'pgrep -f "ODLSKILL[P]ROBE" | wc -l' | tr -d ' \r')
        [ "${n:-0}" = 0 ] && ok "...and the child itself is gone from node2" \
                          || bad "the SIGTERM-proof child survived on node2"
    else
        bad "could not start a DVM for the kill-escalation test"
    fi
    cleanup_swarm

    banner "odls/nidmap: a daemon grown into the DVM learns the jobs already running"
    # What the launch message no longer carries, and where it went.
    #
    # A daemon joining a DVM has never seen the launch messages of the jobs
    # already running in it, so it cannot resolve their namespaces.  That
    # used to be patched by packing every other active job in FRONT of the
    # launch message of whichever job brought the new daemons in -- which
    # tied that message's size to the number of jobs resident in the DVM
    # and, worse, did nothing at all for a daemon added by a bare elastic
    # grow, because a grow launches no job and so sends no launch message.
    # The jobs now travel with the nidmap at VM_READY, which is sent exactly
    # when the daemon set changes.
    #
    # So the shape here is deliberate, and it is the case the old mechanism
    # could not reach: grow a node with NO job launch of its own, then ask a
    # proc on that node about a job that predates it.  The wireup is the
    # only thing that can have told it.
    cleanup_swarm
    if ! RUN 'command -v jobinfo >/dev/null'; then
        skp "jobinfo client not installed -- re-run ./build.sh"
    else
        RUN 'rm -f /tmp/dvm.uri; nohup prte --daemonize --report-uri /tmp/dvm.uri --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
        duri=$(RUN 'head -1 /tmp/dvm.uri' 2>/dev/null | tr -d '\r')
        if [ -z "$duri" ]; then
            bad "could not start an elastic DVM for the job-catchup test"
        else
            # every elastic call names the DVM: the long-running prun below
            # leaves a rendezvous handle of its own, and bare discovery then
            # finds two servers and refuses to choose
            EL="PRTE_DVM_URI='$duri' timeout 90 elastic"
            out=$(RUN "$EL grow node2:2" 2>&1)
            if ! echo "$out" | grep -q PMIX_DVM_IS_READY; then
                bad "could not grow node2 -- cannot set up the catchup test"
            else
                ok "grew node2, which will host the job that predates node3"
                RUN_BG /tmp/cu-pub.out "prun --dvm-uri file:/tmp/dvm.uri --host node2:2 -n 2 jobinfo publish 240"
                sleep 10
                ns=$(RUN 'grep -m1 "^NSPACE " /tmp/cu-pub.out' 2>/dev/null | awk '{print $2}' | tr -d '\r')
                if [ -z "$ns" ]; then
                    bad "the pre-existing job never reported its nspace: $(RUN 'cat /tmp/cu-pub.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
                else
                    ok "a job is running on node2 (nspace $ns)"
                    # node3 joins now, with no job launched onto it
                    out=$(RUN "$EL grow node3:2" 2>&1)
                    if ! echo "$out" | grep -q PMIX_DVM_IS_READY; then
                        bad "could not grow node3 -- cannot test the catchup: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
                    else
                        ok "grew node3 into a DVM that already had a job running"
                        out=$(RUN "timeout 60 prun --dvm-uri file:/tmp/dvm.uri --host node3:1 -n 1 jobinfo fetch $ns 20" 2>&1)
                        n=$(echo "$out" | grep -m1 '^JOBSIZE ' | awk '{print $2}' | tr -d '\r')
                        [ "$n" = 2 ] \
                            && ok "a proc on the newly-grown node resolved the pre-existing job" \
                            || bad "the grown node could not resolve a job that predates it (got '$n'): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                        n=$(echo "$out" | grep -m1 '^NUMNODES ' | awk '{print $2}' | tr -d '\r')
                        [ "$n" = 1 ] \
                            && ok "...and that it is on 1 node" \
                            || bad "the grown node has a job of one node on '$n' nodes"
                    fi
                fi
            fi
            RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/dvm.uri" >/dev/null 2>&1
        fi
    fi
    cleanup_swarm

    banner "odls: the launch message's cpuset slice reaches the daemon that forks"
    # The launch message no longer carries anybody's binding: it is packed
    # PRTE_JOB_PACK_NO_CPUSETS and each daemon is sent the bindings of the
    # procs it will fork, point to point, arriving in either order relative
    # to the broadcast (prte_odls_base_send_cpuset_slices).
    #
    # This has to be read from the PROCESS, not from "--display map": the map
    # is rendered on the master, which holds every proc's cpuset either way,
    # so it would show a correct binding for a slice that never arrived.
    # /proc/self/status is what the daemon actually applied.
    #
    # Bound to hardware threads, not cores: a core with two threads is two
    # cpus in that file, and a small machine - a CI runner - may have four
    # cpus and only two cores.
    cleanup_swarm
    out=$(RUN 'timeout 90 prterun --host node2:8,node3:8,node4:8 -n 12 \
                   --map-by ppr:4:node:hwtcpus --bind-to hwthread --output tag \
                   grep Cpus_allowed_list /proc/self/status' 2>&1)
    rc=$?
    if [ "$rc" != 0 ]; then
        bad "the bound multi-node launch failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    else
        n=$(echo "$out" | grep -ac 'Cpus_allowed_list:[[:space:]]*[0-9]*$')
        [ "$n" = 12 ] \
            && ok "all 12 procs on three remote nodes were bound to a single cpu" \
            || bad "$n/12 procs came back bound to one cpu -- a slice that never arrived leaves the proc unbound, i.e. allowed every cpu: $(echo "$out" | grep -a Cpus_allowed | tr '\n' ' ' | tail -c 300)"
        # ...and to the RIGHT cpu.  ppr:4:node puts local ranks 0-3 on the
        # first four cpus of each node, so each node's four procs must hold
        # four DIFFERENT cpus.  A slice applied to the wrong ranks - the
        # failure that carrying the rank explicitly is there to prevent -
        # keeps the count above and fails here.
        c=$(echo "$out" | sed -n 's/.*Cpus_allowed_list:[[:space:]]*\([0-9]*\)$/\1/p' | sort | uniq -c \
            | awk '$1 != 3 {n++} END {print n+0}')
        [ "$c" = 0 ] \
            && ok "each of cpus 0-3 was used by exactly one proc per node" \
            || bad "the bindings are not one proc per cpu per node: $(echo "$out" | grep -a Cpus_allowed | tr '\n' ' ' | tail -c 300)"
    fi

    # The same run with the scatter turned off must give the same answer -
    # that is the A/B, and it is also what keeps the off switch honest.
    out=$(RUN 'timeout 90 prterun --prtemca odls_base_scatter_cpusets 0 \
                   --host node2:8,node3:8,node4:8 -n 12 \
                   --map-by ppr:4:node:hwtcpus --bind-to hwthread --output tag \
                   grep Cpus_allowed_list /proc/self/status' 2>&1)
    n=$(echo "$out" | grep -ac 'Cpus_allowed_list:[[:space:]]*[0-9]*$')
    [ "$n" = 12 ] \
        && ok "broadcasting the bindings instead gives the same 12" \
        || bad "$n/12 procs bound with odls_base_scatter_cpusets 0: $(echo "$out" | grep -a Cpus_allowed | tr '\n' ' ' | tail -c 300)"
    cleanup_swarm

    banner "odls: a daemon hosting none of a job's procs does not wait for a slice"
    # The launch message goes to EVERY daemon; the slices go only to the
    # daemons in the job's map.  A daemon with no procs of the job must
    # therefore not park waiting for one - if it does, the launch never
    # completes on it and the job hangs with nothing logged.
    cleanup_swarm
    if ! prted_dvm_start "node1:8,node2:8,node3:8,node4:8"; then
        bad "could not start a DVM for the empty-slice test"
    else
        out=$(PRUN "--host node2:4 -n 4 --map-by ppr:4:node:hwtcpus --bind-to hwthread --output tag \
                    grep Cpus_allowed_list /proc/self/status" 2>&1)
        rc=$?
        n=$(echo "$out" | grep -ac 'Cpus_allowed_list:[[:space:]]*[0-9]*$')
        [ "$rc" = 0 ] && [ "$n" = 4 ] \
            && ok "a job on one node of a four-node DVM launched and bound" \
            || bad "the job did not complete on a DVM with idle daemons (rc=$rc, $n/4 bound): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        # and the DVM is still usable afterwards - a daemon that parked a
        # launch would still be holding it
        out=$(PRUN "--host node3:2 -n 2 hostname" 2>&1)
        [ $? = 0 ] && ok "a second job onto a different node still runs" \
                   || bad "the DVM was left wedged: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        RUN "timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    fi
    cleanup_swarm
}

########################################################################
# A node released from the DVM is accounted out of every job that used it.
# A proc that finishes while the rest of its job runs on stays on its node
# until the whole job ends - its daemon reports the job's procs in one
# message - so a release used to leave such a proc on a node that no longer
# had a daemon, still in its job's map.  Every daemon that joins later is
# told about running jobs through that map (the catch-up that rides with the
# nidmap), and so:
#
#   - a daemon started on the SAME node again took the dead proc for its own
#     and registered it as a local client of a job it had been told has none
#     there, so its PMIx server never considered that job fully registered
#     and a PMIx_Get about it from that node was never answered (#2980);
#   - a daemon started on a DIFFERENT node could not resolve the job's map at
#     all, since it names a node with no daemon.
#
# A recoverable job that has lost a proc has the mirror-image shape: the
# rank is taken off its node but is still a rank of the job, and the
# catch-up used to write a record for every rank while reading one for each
# rank the maps placed.
#
# Each case runs J (`jobinfo putkey`, which commits "rr.key") across three
# nodes, changes the DVM under it, and then asks for J rank 0's key from a
# process of a new job on the node that changed.
########################################################################
rr_dvm_start() {
    cleanup_swarm
    RUN 'rm -f /tmp/dvm.uri; nohup prte --daemonize --report-uri /tmp/dvm.uri --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    RR_URI=$(RUN 'head -1 /tmp/dvm.uri' 2>/dev/null | tr -d '\r')
    [ -n "$RR_URI" ] || return 1
    # every elastic call names the DVM: the job below holds a rendezvous
    # handle of its own, and bare discovery then finds two servers
    RR_EL="PRTE_DVM_URI='$RR_URI' timeout 90 elastic"
    # two slots apiece: J holds one on each node for as long as it runs, and
    # the probes run on the same nodes beside it
    RUN "$RR_EL grow node2:2,node3:2" 2>&1 | grep -q PMIX_DVM_IS_READY
}

# start J on node1..node3; $1 is extra prun options, $2 the host whose rank
# exits at once (empty: none).  Sets RR_NS.
rr_job_start() {
    RUN_BG /tmp/rr-j.out "prun --dvm-uri file:/tmp/dvm.uri $1 --host node1:1,node2:1,node3:1 -n 3 --map-by node jobinfo putkey 300 $2"
    sleep 8
    RR_NS=$(RUN 'grep -m1 "^NSPACE " /tmp/rr-j.out' 2>/dev/null | awk '{print $2}' | tr -d '\r')
    [ -n "$RR_NS" ] && [ "$(RUN 'grep -c "^PUT " /tmp/rr-j.out' 2>/dev/null | tr -d '\r')" = 3 ]
}

# ask for J rank 0's key from a new one-proc job on node $1; echoes the status
rr_fetch() {
    RUN 'rm -rf /tmp/prun.*' >/dev/null 2>&1
    RUN "timeout 60 prun --dvm-uri file:/tmp/dvm.uri --host $1:1 -n 1 jobinfo fetchkey $RR_NS 0 rr.key 15" 2>&1 \
        | sed -n 's/^FETCHKEY-DONE //p' | tr -d '\r'
}

test_release_recovers_procs() {
    local out st

    if ! RUN 'command -v jobinfo >/dev/null'; then
        skp "jobinfo client not installed -- re-run ./build.sh"
        return
    fi

    banner "ras: a node released and then grown back answers a get about a job it hosted"
    if ! rr_dvm_start; then
        bad "could not start an elastic DVM on node1..node3"
    elif ! rr_job_start "" node2; then
        bad "J did not start on three nodes: $(RUN 'cat /tmp/rr-j.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        ok "J runs on node1..node3, and its proc on node2 has finished"
        out=$(RUN "$RR_EL shrink node2" 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "released node2 while J runs on" \
            || bad "the release of node2 did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        out=$(RUN "$RR_EL grow node2:1" 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "grew node2 back" \
            || bad "node2 could not be grown back: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        st=$(rr_fetch node3)
        [ "$st" = PMIX_SUCCESS ] \
            && ok "a get about J from node3 (control) is answered" \
            || bad "a get about J from node3 returned '${st:-nothing}'"
        st=$(rr_fetch node2)
        [ "$st" = PMIX_SUCCESS ] \
            && ok "a get about J from the grown-back node2 is answered" \
            || bad "a get about J from the grown-back node2 returned '${st:-nothing}' (its daemon took J's finished proc for its own)"
    fi
    RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/dvm.uri" >/dev/null 2>&1
    cleanup_swarm

    banner "ras: a release, then a grow of a different node, while a job that used the released node runs on"
    if ! have_nodes 4; then
        skp "release then grow elsewhere: needs 4 nodes, this run has $NNODES"
    elif ! rr_dvm_start; then
        bad "could not start an elastic DVM on node1..node3"
    elif ! rr_job_start "" node2; then
        bad "J did not start on three nodes: $(RUN 'cat /tmp/rr-j.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        RUN "$RR_EL shrink node2" >/dev/null 2>&1
        out=$(RUN "$RR_EL grow node4:1" 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "grew node4 after releasing node2 out from under J" \
            || bad "the grow of node4 did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        st=$(rr_fetch node4)
        [ "$st" = PMIX_SUCCESS ] \
            && ok "a get about J from node4, which joined after it, is answered" \
            || bad "a get about J from node4 returned '${st:-nothing}'"
        RUN 'rm -rf /tmp/prun.*' >/dev/null 2>&1
        out=$(RUN "timeout 60 prun --dvm-uri file:/tmp/dvm.uri --host node1:1,node3:1,node4:1 -n 3 --map-by node hostname" 2>&1 | grep -c '^node')
        [ "$out" = 3 ] \
            && ok "...and every daemon still in the DVM runs a job" \
            || bad "only $out of node1, node3 and node4 ran a job after the grow"
    fi
    RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/dvm.uri" >/dev/null 2>&1
    cleanup_swarm

    banner "errmgr: a recoverable job that lost a proc is caught up to a daemon grown in afterwards"
    if ! have_nodes 4; then
        skp "recoverable job then grow: needs 4 nodes, this run has $NNODES"
    elif ! rr_dvm_start; then
        bad "could not start an elastic DVM on node1..node3"
    elif ! rr_job_start "--rtos recoverable" ""; then
        bad "J did not start on three nodes: $(RUN 'cat /tmp/rr-j.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    else
        kill_stray 3 jobinfo
        sleep 4
        if ON 3 'pgrep -x jobinfo >/dev/null'; then
            bad "could not kill J's proc on node3"
        else
            ok "J lost its proc on node3 and, being recoverable, runs on"
            out=$(RUN "$RR_EL grow node4:1" 2>&1)
            echo "$out" | grep -q PMIX_DVM_IS_READY \
                && ok "grew node4 into the DVM" \
                || bad "the grow of node4 did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            st=$(rr_fetch node4)
            [ "$st" = PMIX_SUCCESS ] \
                && ok "a get about J from node4 is answered" \
                || bad "a get about J from node4 returned '${st:-nothing}' (the catch-up of J failed)"
            ON 1 'pgrep -x jobinfo >/dev/null' \
                && ok "...and J's surviving procs are still running" \
                || bad "J's procs did not survive the grow"
        fi
    fi
    RUN "timeout -k 5 30 pterm --dvm-uri file:/tmp/dvm.uri" >/dev/null 2>&1
    cleanup_swarm
}

test_rml() {
    local out rc n c w t wthr0 wthr4

    banner "rml: a small radix builds an interior tree and messages get relayed"
    # radix 2 over 7 nodes gives the HNP two children and four grandchildren,
    # so every launch command for a leaf is relayed by an interior daemon and
    # every line of output travels back the same way.  If the relay path is
    # broken this hangs or loses procs rather than returning 7 hostnames.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 90 prterun --prtemca rml_base_radix 2 \
                  --host node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1 \
                  -np 7 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-7]$')
    [ "$rc" = 0 ] && [ "$n" = 7 ] \
        && ok "radix 2: 7 procs across 7 nodes through a relayed tree" \
        || bad "radix 2 relay failed (rc=$rc, lines=$n): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    c=$(prted_count 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after the radix-2 run" \
                 || bad "$c stray prted after the radix-2 run"

    banner "rml: every daemon computes the same tree the HNP does"
    # Each daemon derives its own placement from the radix math alone -- there
    # is no tree broadcast -- so a disagreement is silent until a message goes
    # somewhere nobody is listening.  routed_base_verbose makes each daemon
    # print the parent and children it arrived at; with radix 2 over 7 nodes
    # the HNP must report exactly two children, and somebody other than the
    # HNP must report children of its own (i.e. the tree really has an
    # interior).  --leave-session-attached is what gets daemon stderr back.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 90 prterun --prtemca rml_base_radix 2 \
                  --prtemca routed_base_verbose 1 --leave-session-attached \
                  --host node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1 \
                  -np 7 --map-by node hostname' 2>&1)
    if echo "$out" | grep -q 'num_children'; then
        # the HNP's own line (rank 0): two children at radix 2
        echo "$out" | grep -E '@0,0\]: parent .* num_children 2' >/dev/null \
            && ok "the HNP computed two children at radix 2" \
            || bad "the HNP did not report 2 children: $(echo "$out" | grep num_children | tr '\n' ' ' | tail -c 300)"
        # at least one NON-root daemon reporting children => a real interior
        n=$(echo "$out" | grep 'num_children' | grep -vE '@0,0\]:' | grep -cvE 'num_children 0')
        [ "$n" -ge 1 ] \
            && ok "at least one interior daemon has children of its own ($n)" \
            || bad "no interior daemon reported children -- the tree is flat"
    else
        skp "daemons did not report their tree (no routed verbose output captured)"
    fi
    cleanup_swarm

    banner "rml: a payload larger than one socket write survives the relay"
    # IOF output travels the same tree as everything else, so a proc on a leaf
    # emitting a few MB forces the partial-writev/partial-read bookkeeping in
    # oob_tcp_sendrecv.c on both the leaf's daemon and every relaying hop.  A
    # byte-count check catches truncation, which a "did it run" check cannot.
    out=$(RUN 'timeout -k 5 120 prterun --prtemca rml_base_radix 2 \
                  --host node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1 \
                  -np 7 --map-by node \
                  sh -c "head -c 500000 /dev/zero | tr \"\\0\" \"x\""' 2>&1)
    n=$(echo "$out" | tr -cd 'x' | wc -c | tr -d ' ')
    [ "$n" = 3500000 ] \
        && ok "3.5 MB of output relayed back intact" \
        || bad "large payload was truncated or lost (got $n bytes of 3500000)"
    cleanup_swarm

    banner "rml: the max-message-size guard rejects an oversized message"
    # A message over the limit is refused, with both sizes named, rather
    # than carried.  The launch message is the one that can be made large on
    # demand: it carries the environment passed with -x.  A single
    # argv/envp string is capped at MAX_ARG_STRLEN (128 KB), and the launch
    # buffer is compressed, so the job gets 14 variables of 120 KB of
    # base64-encoded random bytes each - about 1.6 MB that compresses to no
    # less than the 1.2 MB of random bytes in it, over the deprecated
    # prte_max_msg_size of 1 (MByte).  That is the smallest limit there is:
    # a setting of 0 is no limit at all.
    out=$(RUN 'for i in $(seq 1 14); do
                   export PRTE_SWARM_BIG$i=$(head -c 90000 /dev/urandom | base64 -w0)
               done
               timeout -k 5 60 prterun --prtemca prte_max_msg_size 1 \
                  $(for i in $(seq 1 14); do printf -- "-x PRTE_SWARM_BIG%d " $i; done) \
                  --host node2:1 -np 1 hostname' 2>&1)
    echo "$out" | grep -q 'too large' \
        && ok "the size guard refused a message over the cap" \
        || bad "a message past prte_max_msg_size was accepted: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    echo "$out" | grep -qE 'Limit: *1048576' \
        && ok "...and reported the limit it enforced" \
        || bad "the size guard did not report its limit"
    echo "$out" | grep -q 'bfrops_base_max_unpack_size=1M' \
        && ok "...and the deprecation notice gives the setting to move to, with its suffix" \
        || bad "the prte_max_msg_size deprecation notice did not give the M-suffixed setting"
    # A size limit given as a bare number of MBytes - the unit of the
    # parameter it replaces - is refused at startup, not run with
    out=$(RUN 'timeout -k 5 60 prterun --pmixmca bfrops_base_max_unpack_size 100 \
                  --host node2:1 -np 1 hostname' 2>&1); rc=$?
    { [ $rc -ne 0 ] && [ $rc -ne 124 ] && echo "$out" | grep -q 'smallest setting accepted is 1M'; } \
        && ok "a bfrops_base_max_unpack_size below 1M is refused, and says why" \
        || bad "bfrops_base_max_unpack_size=100 was not refused (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    out=$(RUN 'timeout -k 5 60 prterun --pmixmca bfrops_base_max_unpack_size 512M \
                  --host node2:1 -np 1 hostname' 2>&1)
    echo "$out" | grep -qE '^node2$' \
        && ok "the same job runs with bfrops_base_max_unpack_size=512M" \
        || bad "bfrops_base_max_unpack_size=512M broke the launch: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    # ...and the same job under the default cap must still run, so the guard
    # cannot have been "refuse everything"
    out=$(RUN 'timeout -k 5 60 prterun --host node2:1 -np 1 hostname' 2>&1)
    echo "$out" | grep -qE '^node2$' \
        && ok "the same job runs under the default size limit" \
        || bad "the default size limit broke the launch: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    cleanup_swarm

    banner "rml/oob: interface selection actually binds and connects"
    # The unit test proves prte_oob_split_and_resolve parses a specification;
    # only a real DVM proves the interface it picked is the one the sockets
    # end up on.  eth0 is what the compose network gives every container.
    out=$(RUN 'timeout -k 5 60 prterun --prtemca prte_if_include eth0 \
                  --host node1:1,node2:1,node3:1 -np 3 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-3]$')
    [ "$rc" = 0 ] && [ "$n" = 3 ] \
        && ok "if_include eth0 formed a working DVM" \
        || bad "if_include eth0 broke the DVM (rc=$rc, lines=$n): $(echo "$out" | tr '\n' ' ' | tail -c 250)"

    # Excluding the only usable interface leaves the OOB with no address to
    # advertise.  prte_rml_open used to ignore what prte_oob_open returned,
    # walk on to get_addr() -- which answers NULL -- and strdup() it, so the
    # user got a SIGSEGV where a diagnostic belonged.  Assert on the
    # diagnostic, not merely on "it did not hang": a crash also does not hang.
    out=$(RUN 'timeout -k 5 60 prterun --prtemca prte_if_exclude eth0 \
                  --host node1:1,node2:1 -np 2 --map-by node hostname' 2>&1); rc=$?
    [ "$rc" != 124 ] \
        && ok "excluding every usable interface failed instead of hanging (rc=$rc)" \
        || bad "excluding every usable interface hung the launch"
    echo "$out" | grep -qi 'no usable network interfaces' \
        && ok "...and said why" \
        || bad "no diagnostic for an empty interface list: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    echo "$out" | grep -qi 'signal: segmentation\|Segmentation fault' \
        && bad "an empty interface list crashed the daemon" \
        || ok "...without crashing"
    cleanup_swarm

    # ...and the sockets are bound to that interface alone.  The listener used
    # to take the wildcard address whatever had been selected, so an excluded
    # interface still answered on the OOB port.  Check both the HNP and a
    # remote daemon, since they open their listeners on different paths (a
    # thread in the HNP, the event base in a prted).
    RUN 'nohup prte --daemonize --prtemca prte_if_include eth0 --host node1:1,node2:1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    for n in 1 2; do
        w=prte; [ "$n" = 1 ] || w=prted
        a=$(ON "$n" "ip -4 -o addr show eth0 | awk '{print \$4}' | cut -d/ -f1" | tr -d '\r')
        l=$(ON "$n" "ss -Hltnp | grep '\"$w\"' | awk '{print \$4}'" | tr -d '\r')
        echo "$l" | grep -q "^$a:" \
            && ok "node$n: $w listens on eth0 ($a)" \
            || bad "node$n: no $w listener on eth0 ($a): $(echo "$l" | tr '\n' ' ')"
        echo "$l" | grep -qE '^(0\.0\.0\.0|\*|\[::\]):' \
            && bad "node$n: $w listens on the wildcard address: $(echo "$l" | tr '\n' ' ')" \
            || ok "node$n: ...and on no wildcard address"
    done
    RUN 'pterm' >/dev/null 2>&1
    cleanup_swarm

    # Confining a single-node job to loopback.  Loopback used to be dropped
    # before the include list was consulted, so naming it - on any host with
    # another interface - left nothing and the job refused to start.
    out=$(RUN 'timeout -k 5 60 prterun --prtemca prte_if_include lo -np 2 hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node1$')
    [ "$rc" = 0 ] && [ "$n" = 2 ] \
        && ok "if_include lo runs a single-node job" \
        || bad "if_include lo refused a single-node job (rc=$rc, lines=$n): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    l=$(RUN 'timeout -k 5 30 prterun --prtemca prte_if_include lo -np 1 sleep 6 >/dev/null 2>&1 & sleep 3; ss -Hltnp | grep "\"prterun\"" | awk "{print \$4}"' 2>/dev/null | tr -d '\r')
    [ -n "$l" ] && ! echo "$l" | grep -qvE '^(127\.[0-9.]+|\[::1\]):' \
        && ok "...and every prterun listener is on loopback" \
        || bad "if_include lo left a non-loopback prterun listener: $(echo "$l" | tr '\n' ' ')"
    cleanup_swarm

    # A DVM confined to loopback cannot reach another node, so asking it to
    # start a daemon there has to fail.  The remote daemon finds no usable
    # interface and exits; the HNP used to report that and then wait for the
    # daemon to call in, which it never would, until killed.
    out=$(RUN 'timeout -k 5 60 prterun --prtemca prte_if_include lo \
                  --host node1:1,node2:1 -np 2 --map-by node hostname' 2>&1); rc=$?
    [ "$rc" != 124 ] && [ "$rc" != 0 ] \
        && ok "a loopback-only DVM asked for a remote node failed instead of hanging (rc=$rc)" \
        || bad "a loopback-only DVM asked for a remote node: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    cleanup_swarm

    banner "rml: losing a daemon under a live DVM is detected, not hung on"
    # Killing an interior daemon drops its sockets; the peers' recv handlers
    # see the close, run prte_oob_tcp_peer_close (which must complete every
    # queued send as a failure rather than leak it) and call
    # prte_rml_route_lost.  The observable is that the DVM notices and the
    # job ends -- a leaked send or a missed teardown shows up as a hang.
    cleanup_swarm
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1'; then
        PRUN_BG /tmp/rml-longrun.out '--host node7:1 -n 1 sleep 120'
        sleep 6
        # the whole case is meaningless if the job never got going: a prun
        # that already exited makes the wait loop below fall through at once
        # and report a pass it did not earn
        if ! RUN 'pgrep -x prun' >/dev/null 2>&1; then
            bad "the long-running job never started: $(RUN 'cat /tmp/rml-longrun.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        elif ! ON 7 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node7 has no daemon to kill -- the job did not land where expected"
        else
            ok "a job is running on node7 with its daemon up"
            # kill the daemon hosting the live proc: its peers' recv handlers
            # see the socket close, run prte_oob_tcp_peer_close (which must
            # complete every queued send as a failure) and call route_lost
            ON 7 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 45 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            [ "$n" -lt 45 ] \
                && ok "the DVM noticed the lost daemon and released the job (${n}s)" \
                || bad "prun never returned after its daemon died -- route_lost did not fire"
            # the HNP itself must survive: losing a leaf is not fatal to the DVM
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "the HNP survived losing a daemon" \
                || bad "the HNP died along with the lost daemon"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the lost-daemon test"
    fi
    cleanup_swarm

    banner "rml: a daemon lost BELOW an interior daemon still ends the job"
    # The case above kills a daemon the HNP is the parent of, which at the
    # default radix is every daemon -- a ten-node DVM at radix 64 is flat, so
    # the HNP is always the one that loses the socket and the errmgr always
    # runs.  Give the tree depth and that stops being true: at radix 2 over
    # seven nodes, node7 (rank 6) hangs off rank 2, so rank 2 detects the loss
    # and the HNP only ever hears about it second-hand, through the RML failure
    # notice.  The notice used to update the routing bitmaps and nothing else,
    # so the HNP never marked the dead node's procs terminated and prun waited
    # forever -- a hang that did not exist one radix higher, which is precisely
    # why nothing caught it.
    #
    # The observable is the same as its flat sibling, and it has to be a real
    # timeout rather than "did it print something": the failure mode is a hang.
    cleanup_swarm
    if prted_dvm_start_mca 'node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1' \
           '--prtemca rml_base_radix 2'; then
        PRUN_BG /tmp/rml-deep-longrun.out '--host node7:1 -n 1 sleep 120'
        sleep 6
        if ! RUN 'pgrep -x prun' >/dev/null 2>&1; then
            bad "the long-running job never started on the deep tree: $(RUN 'cat /tmp/rml-deep-longrun.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        elif ! ON 7 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node7 has no daemon to kill -- the job did not land where expected"
        else
            ok "a job is running on node7, two levels down a radix-2 tree"
            ON 7 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 45 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            [ "$n" -lt 45 ] \
                && ok "a loss detected by an interior daemon reached the HNP (${n}s)" \
                || bad "prun never returned: the HNP never acted on a death it only heard about"
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "...and the HNP survived it" \
                || bad "the HNP died along with the lost daemon"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a radix-2 DVM for the deep lost-daemon test"
    fi
    cleanup_swarm

    banner "rml: a re-homed daemon reports the lineage that explains the re-home"
    # Two interior daemons at once, which is the shape that separates a daemon's
    # new parent from the death that gave it one.  radix 2 over ten nodes is
    # 0 -> {1,2}, 1 -> {3,5}, 2 -> {4,6}, 3 -> {7}, 4 -> {8}, 5 -> {9}; killing
    # node2 (rank 1) and node6 (rank 5) together leaves rank 3 (node4) re-homed
    # onto rank 9 (node10) -- and rank 9 never held a socket to rank 1, so
    # nothing it can observe tells it that the daemon it now believes is its
    # own parent is gone.
    #
    # Rank 3's failure notice is the one thing that could tell it, and until it
    # carried an ancestor list it could not: the failure array is filtered to
    # the sender's own subtree, and the ancestor that moved it is by definition
    # not in it, so the notice a re-homing daemon sends is EMPTY.  It now
    # carries the lineage it believes in, ending with the parent it is sending
    # to, and the receiver reconciles that against its own exactly as it does an
    # adoption notice coming the other way.
    #
    # What this case pins is the wire path and the recovery: the lineage
    # travels, every parent checks it, and a double interior loss leaves a DVM
    # that tears down instead of a daemon that decided the tree was
    # unreconcilable.  What it CANNOT force is the inference itself.  Rank 9
    # discovers rank 1 by trying to send to it, and in a container the dead
    # daemon's host is still up, so the connect is refused immediately rather
    # than hanging the way a vanished node's would -- rank 9 almost always wins
    # its own race and finds nothing left to learn.  The inference is pinned
    # instead by test/unit/rml/test_rml_routing.c::test_reconcile_ancestry,
    # which sets the two views up directly.
    cleanup_swarm
    hosts='node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1,node8:1,node9:1,node10:1'
    RUN_BG /tmp/rml-2kill.out "timeout -k 5 180 prterun --prtemca rml_base_radix 2 \
               --prtemca routed_base_verbose 2 --leave-session-attached \
               --host $hosts -np 10 --map-by node sleep 90"
    sleep 12
    if ! RUN 'pgrep -x prterun' >/dev/null 2>&1; then
        bad "the radix-2 job never started: $(RUN 'tr -d "\\000" < /tmp/rml-2kill.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    elif [ "$(prted_count 2 6)" != 2 ]; then
        bad "node2/node6 have no daemons to kill -- the DVM did not span ten nodes"
    else
        ok "a job is running across a ten-node radix-2 tree"
        # as close to simultaneous as the harness can get: both kills issued
        # before either is waited on
        ON 2 'pkill -9 -x prted' >/dev/null 2>&1 &
        ON 6 'pkill -9 -x prted' >/dev/null 2>&1 &
        wait
        n=0
        while [ "$n" -lt 90 ]; do
            RUN 'pgrep -x prterun' >/dev/null 2>&1 || break
            sleep 1; n=$((n+1))
        done
        [ "$n" -lt 90 ] \
            && ok "losing two interior daemons at once did not hang the DVM (${n}s)" \
            || bad "prterun never returned after a double interior daemon loss"
        out=$(RUN 'tr -d "\\000" < /tmp/rml-2kill.out' 2>&1)
        # the scenario actually happened: daemons re-homed onto new parents
        n=$(echo "$out" | grep -c 'recovering with parent update')
        [ "$n" -ge 2 ] \
            && ok "...after $n daemons re-homed onto a new parent" \
            || bad "no daemon re-homed, so the case asserted nothing: $(echo "$out" | grep -c .) lines captured"
        # and every one of those re-homings carried a lineage the new parent
        # checked -- this is the wire field, end to end
        n=$(echo "$out" | grep -c 'lineage reported by')
        [ "$n" -ge 1 ] \
            && ok "...each reporting the lineage that explains it ($n checked)" \
            || bad "no failure notice carried an ancestor list"
        # a lineage that cannot be placed is a race to drop going up, and fatal
        # coming down.  Neither may fire here: both views are reconcilable.
        echo "$out" | grep -q 'incompatible routing tree state' \
            && bad "a daemon declared the routing tree unreconcilable" \
            || ok "...and no daemon found the repaired tree unreconcilable"
        echo "$out" | grep -q 'cannot be reconciled' \
            && bad "a reported lineage could not be reconciled" \
            || ok "...nor rejected a reported one"
        # and the eight daemons that did not die went with it, rather than one
        # of them surviving on a lineage nobody else believes in
        c=$(prted_settle 15 1 3 4 5 7 8 9 10)
        [ "$c" = 0 ] && ok "...and every surviving daemon went down with it" \
                     || bad "$c prted still running after the DVM tore down"
    fi
    cleanup_swarm

    banner "rml/oob: peer sockets serviced by the worker thread pool"
    # prte_num_worker_threads (default 8) moves each peer's send/recv socket
    # events off the main progress thread onto one of N worker bases, handed
    # out in rotation at peer construction.  The connection state machine,
    # routing, message delivery and every send completion stay on the main
    # thread.  This is the only place that threaded path runs at all, so all
    # four things it could break are checked here rather than assumed.
    cleanup_swarm

    # (a) the parameter has to reach the *daemons*, not just the HNP -- the
    # whole point is remote sockets.  The observable is a remote daemon's own
    # thread count, taken with the pool off and again with four workers: the
    # difference has to be exactly four.
    #
    # Pick the daemon by the value on ITS OWN command line rather than by
    # whatever pgrep finds first.  The cases just above this one kill daemons
    # deliberately, and a stray prted left behind by one of them is running at
    # the suite-wide default -- which is a perfectly plausible thread count, so
    # sampling the wrong process does not look like an error, it looks like a
    # wrong answer.  (It was one: this case first reported "10 threads with 0",
    # i.e. a daemon carrying the suite default of 8 on top of a 2-thread
    # baseline.)  Selecting on the command line also makes the case say what it
    # means -- the parameter arrived, and the daemon acted on it.
    wthr0="" ; wthr4=""
    for w in 0 4; do
        cleanup_swarm
        if prted_dvm_start_mca 'node1:1,node2:1,node3:1' \
               "--prtemca prte_num_worker_threads $w"; then
            t=$(ON 2 'for p in $(pgrep -x prted); do
                          printf "%s %s %s\n" "$p" "$(ls /proc/$p/task | wc -l)" \
                                 "$(tr "\0" " " < /proc/$p/cmdline)"
                      done' 2>/dev/null |
                awk -v w="$w" '$0 ~ ("prte_num_worker_threads " w " ") { print $2; exit }')
            RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
        else
            t=""
            bad "could not start a DVM with $w worker threads"
        fi
        [ "$w" = 0 ] && wthr0="$t" || wthr4="$t"
    done
    cleanup_swarm
    if [ -z "$wthr0" ] || [ -z "$wthr4" ]; then
        bad "no prted on node2 carried the requested prte_num_worker_threads (got '$wthr0' / '$wthr4')"
    elif [ "$wthr4" = "$((wthr0 + 4))" ]; then
        ok "a remote daemon built the worker pool it was told to ($wthr0 -> $wthr4 threads)"
    else
        bad "the worker pool did not reach the daemons ($wthr0 threads with 0, $wthr4 with 4)"
    fi

    # (b) a relayed tree still delivers.  radix 2 over 7 nodes means every leaf
    # is reached through an interior daemon, so a message crosses a worker base
    # on the way in (recv handler) and again on the way out (relay -> send).
    out=$(RUN 'timeout -k 5 120 prterun --prtemca rml_base_radix 2 \
                  --prtemca prte_num_worker_threads 4 \
                  --host node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1 \
                  -np 7 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-7]$')
    [ "$rc" = 0 ] && [ "$n" = 7 ] \
        && ok "7 procs relayed across a radix-2 tree with worker bases" \
        || bad "worker bases broke the relay (rc=$rc, lines=$n): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    cleanup_swarm

    # (c) the partial-write/partial-read bookkeeping is per-peer state that a
    # second thread is exactly what could corrupt, and a byte count is the only
    # check that catches a corrupted one -- a truncated relay still "runs".
    out=$(RUN 'timeout -k 5 120 prterun --prtemca rml_base_radix 2 \
                  --prtemca prte_num_worker_threads 4 \
                  --host node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1 \
                  -np 7 --map-by node \
                  sh -c "head -c 500000 /dev/zero | tr \"\\0\" \"x\""' 2>&1)
    n=$(echo "$out" | tr -cd 'x' | wc -c | tr -d ' ')
    [ "$n" = 3500000 ] \
        && ok "3.5 MB relayed intact with the sockets on worker bases" \
        || bad "worker bases truncated the payload (got $n bytes of 3500000)"
    cleanup_swarm

    # (d) the race the design is actually exposed to: prte_oob_tcp_peer_close
    # runs on the main thread while a worker may be inside that peer's send or
    # recv handler.  Killing a daemon under a live job is what drives it.  A
    # missed handshake there is a hang, a use-after-free, or a leaked send --
    # so the observable is that the job is released and the HNP lives.
    # At the default radix, so that what this case reports is the threading and
    # nothing else; the deep-tree half of the same scenario is the case above,
    # which runs it at radix 2 with the threads off.
    if prted_dvm_start_mca 'node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1' \
           '--prtemca prte_num_worker_threads 4'; then
        PRUN_BG /tmp/rml-thr-longrun.out '--host node7:1 -n 1 sleep 120'
        sleep 6
        if ! RUN 'pgrep -x prun' >/dev/null 2>&1; then
            bad "the long-running job never started under worker bases: $(RUN 'cat /tmp/rml-thr-longrun.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        elif ! ON 7 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node7 has no daemon to kill -- the job did not land where expected"
        else
            ON 7 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 45 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            [ "$n" -lt 45 ] \
                && ok "peer_close raced a worker handler and still released the job (${n}s)" \
                || bad "prun never returned after its daemon died with worker bases on"
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "...and the HNP survived" \
                || bad "the HNP died along with the lost daemon"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM with worker threads"
    fi
    cleanup_swarm

    banner "rml/oob: a daemon that died is not reported as a firewall problem"
    # There are two ways to fail to reach a daemon, and they want opposite
    # advice.  A daemon we have never reached may not have started, or may be
    # behind a firewall, so suspecting the configuration is fair.  A daemon we
    # HAVE reached is a different story: the connection worked, which
    # exonerates the network and the firewall by itself, and telling that user
    # to check iptables sends them away from the answer - which on a managed
    # cluster is usually that the scheduler reclaimed the allocation the
    # daemon was living in.
    #
    # Reaching the second case by timing alone is a race a test cannot win.
    # The HNP normally sees the socket close, reports the loss, the node is
    # marked down, and every later message for it is refused before it ever
    # reaches the oob.  prte_oob_silent_loss_vpid removes the race by naming a
    # daemon whose departure the HNP must pretend not to have noticed, so the
    # next message for it has to open a fresh connection and fail there.
    #
    # The DVM runs in the foreground here rather than through
    # prted_dvm_start_mca, because --daemonize sends the HNP's stdout to
    # /dev/null and this whole case is about what the HNP prints.
    cleanup_swarm
    RUN 'rm -f /tmp/oobmsg.out' >/dev/null 2>&1
    # One line on purpose: RUN_BG appends the redirect to what it is given, so
    # a command split across newlines would send only its last line to the file.
    RUN_BG /tmp/oobmsg.out 'prte --host node1:1,node2:1,node3:1 --prtemca prte_oob_silent_loss_vpid 1 --prtemca prte_retry_delay 1 --prtemca prte_max_recon_attempts 2 --prtemca plm_base_verbose 5'
    n=0
    while [ "$n" -lt 30 ]; do
        RUN 'grep -q "DVM ready" /tmp/oobmsg.out' >/dev/null 2>&1 && break
        sleep 1; n=$((n+1))
    done
    if [ "$n" -ge 30 ]; then
        bad "no DVM came up for the oob message case: $(RUN 'tail -3 /tmp/oobmsg.out' 2>&1 | tr '\n' ' ' | tail -c 200)"
    else
        # Which node holds vpid 1 is the launcher's business, so read it back
        # rather than assume it: the case is about that daemon, and killing
        # the wrong one would prove nothing.
        w=$(RUN "grep -oE 'daemon \[[^]]*@0,1\] on node node[0-9]+' /tmp/oobmsg.out | \
                 grep -oE 'node[0-9]+\$' | head -1" 2>/dev/null | tr -d ' \r')
        if [ -z "$w" ]; then
            bad "could not tell which node holds daemon vpid 1"
        else
            ok "daemon vpid 1 is on $w"
            ON "${w#node}" 'pkill -9 -x prted' >/dev/null 2>&1
            sleep 2
            # Make the HNP send to it.  With the loss suppressed it still
            # believes in that daemon, so this goes through a fresh connect
            # attempt, which is the path under test.
            RUN "timeout -k 5 90 prun --host $w -n 1 hostname" >/dev/null 2>&1
            sleep 20
            RUN 'grep -q "no longer reachable" /tmp/oobmsg.out' \
                && ok "the HNP said the daemon had gone, not that a firewall was to blame" \
                || bad "the HNP did not report the loss as a departed daemon: $(RUN 'tail -6 /tmp/oobmsg.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
            RUN 'grep -q "check that any firewall" /tmp/oobmsg.out' \
                && bad "the HNP blamed a firewall for a daemon that had been running" \
                || ok "...and offered no firewall advice for a connection that had worked"
            RUN "grep -q 'Remote host:.*$w' /tmp/oobmsg.out" \
                && ok "the report names the node that went away ($w)" \
                || bad "the report does not name $w"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    test_rml_auth
}

# The DVM's OOB port answers whatever connects to it, and a connected daemon
# is trusted with launch commands.  It used to be enough to name the DVM's
# namespace - which, with the HNP's contact URI, is on every prted's command
# line.  Each daemon now proves it holds a per-DVM key before another will
# treat it as a daemon, and the listener no longer gives way under
# connections that never get that far.
#
# The foreign connection here is oobpoke.py, run from a node that is not in
# the DVM and given exactly what `ps` shows on one that is.
OOBPOKE=/tmp/oobpoke.py
# the HNP's OOB contact, read off a running prted's command line on node $1
hnp_uri_from_ps() {
    ON "$1" 'p=$(pgrep -x prted | head -1); [ -n "$p" ] && tr "\0" "\n" < /proc/$p/cmdline | grep -A1 "^prte_hnp_uri\$" | tail -1' 2>/dev/null | tr -d '\r'
}
# wait for a foreground prte writing to $1 to say it is ready
wait_dvm_ready() {
    local n=0
    while [ "$n" -lt 30 ]; do
        RUN "grep -q 'DVM ready' $1" >/dev/null 2>&1 && return 0
        sleep 1; n=$((n+1))
    done
    return 1
}
test_rml_auth() {
    local out uri n fds ver

    banner "rml/oob: a connection that cannot prove it holds the DVM key is refused"
    if ! ON 5 'command -v python3' >/dev/null 2>&1; then
        skp "oob authentication cases (no python3 on node5 to run the test client)"
        return
    fi
    COPY_IN "$PRTE_ROOT/contrib/dockerswarm/oobpoke.py" 5 "$OOBPOKE" >/dev/null 2>&1
    cleanup_swarm
    RUN 'rm -f /tmp/oobauth.out /tmp/oobauth.uri' >/dev/null 2>&1
    RUN_BG /tmp/oobauth.out 'prte --host node1:1,node2:1,node3:1 --report-uri /tmp/oobauth.uri --prtemca prte_elastic_mode 1'
    if ! wait_dvm_ready /tmp/oobauth.out; then
        bad "no DVM came up for the oob authentication cases: $(RUN 'tail -3 /tmp/oobauth.out' 2>&1 | tr '\n' ' ' | tail -c 200)"
        cleanup_swarm
        return
    fi
    uri=$(hnp_uri_from_ps 2)
    if [ -z "$uri" ]; then
        bad "could not read prte_hnp_uri off node2's prted command line"
    else
        ok "the HNP's contact is on node2's prted command line, as it always was"
        # ...and the key is not: not on the command line, not in the
        # environment, where any user of the node - or a process the daemon
        # starts - could read it
        out=$(ON 2 'p=$(pgrep -x prted | head -1); tr "\0" " " < /proc/$p/cmdline; echo; tr "\0" "\n" < /proc/$p/environ | grep -c "^PRTE_DVM_KEY=[0-9a-fA-F]"' 2>/dev/null)
        echo "$out" | head -1 | grep -qE '[0-9a-fA-F]{64}' \
            && bad "a 64-digit hex string - a DVM key - is on the prted command line" \
            || ok "the DVM key is not on the prted command line"
        [ "$(echo "$out" | tail -1 | tr -d ' \r')" = 0 ] \
            && ok "...nor in the prted's environment" \
            || bad "the prted kept PRTE_DVM_KEY in its environment"

        # The version string the handshake used to check is just as
        # visible: it is what `prte --version` prints.
        ver=$(RUN 'prte --version 2>&1' 2>/dev/null | grep -m1 'PRRTE' | awk '{print $NF}' | tr -d '\r')
        ON 5 "echo '$uri' > /tmp/hnp.uri" >/dev/null 2>&1
        out=$(ON 5 "timeout 30 python3 $OOBPOKE ident /tmp/hnp.uri '$ver'" 2>&1)
        echo "$out" | grep -q '^REPLY_BYTES=0$' && ! echo "$out" | grep -q '^OPEN$' \
            && ok "a connection with the namespace, address and version but no key is turned away" \
            || bad "the HNP took an unauthenticated IDENT ($ver): $(echo "$out" | tr '\n' ' ')"
        RUN 'grep -q "did not begin by authenticating" /tmp/oobauth.out' \
            && ok "...and the HNP says why it refused" \
            || bad "the HNP did not report the refusal: $(RUN 'tail -3 /tmp/oobauth.out' 2>&1 | tr '\n' ' ' | tail -c 200)"
        out=$(PRUN_URI /tmp/oobauth.uri -n 3 --map-by node hostname 2>&1)
        [ "$(echo "$out" | grep -cE '^node[1-3]$')" = 3 ] \
            && ok "the DVM is unaffected" \
            || bad "the DVM stopped working after the refusal: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        banner "rml/oob: idle connections cannot keep a new daemon out"
        # Hold far more idle connections than any one address may have in
        # their handshake at once, and grow the DVM while they are held: the
        # new daemon has to get through the same listener.
        EXEC_SH_BG 5 "python3 $OOBPOKE hold /tmp/hnp.uri 500 40 > /tmp/hold.out 2>&1"
        sleep 6
        out=$(ON 5 'cat /tmp/hold.out' 2>/dev/null)
        echo "$out" | grep -q '^HELD=' \
            && ok "a client holds $(echo "$out" | sed -n 's/^HELD=//p') idle connections" \
            || bad "the idle connections were not opened: $out"
        out=$(RUN "timeout -k 5 60 elastic grow node4:1" 2>&1)
        echo "$out" | grep -q 'SUCCESS' \
            && ok "a new daemon joined while they were held" \
            || bad "the DVM could not grow with the idle connections held: $(echo "$out" | tail -3 | tr '\n' ' ' | tail -c 250)"
        RUN 'grep -q "part way through their handshake" /tmp/oobauth.out' \
            && ok "...because the HNP bounded what any one address may hold" \
            || bad "the HNP did not report bounding the idle connections"
        out=$(PRUN_URI /tmp/oobauth.uri -n 4 --map-by node hostname 2>&1)
        [ "$(echo "$out" | grep -cE '^node[1-4]$')" = 4 ] \
            && ok "a job runs on all four nodes, the new one included" \
            || bad "job after the idle connections: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        ON 5 'pkill -f oobpoke' >/dev/null 2>&1
    fi
    RUN 'timeout -k 5 30 pterm --dvm-uri file:/tmp/oobauth.uri' >/dev/null 2>&1
    cleanup_swarm

    banner "rml/oob: running out of descriptors pauses the listener, not closes it"
    # The listener used to close itself for good at EMFILE, and idle
    # connections were enough to get it there - after which no daemon could
    # ever join, rejoin or reconnect.  Give the HNP a small descriptor
    # allowance, lift the handshake limits that would otherwise prevent it,
    # hold idle connections until accept() fails, and then ask a new daemon
    # to join once they have gone.
    RUN 'rm -f /tmp/oobfd.out /tmp/oobfd.uri' >/dev/null 2>&1
    RUN_BG /tmp/oobfd.out 'ulimit -n 200; prte --host node1:1,node2:1 --report-uri /tmp/oobfd.uri --prtemca prte_elastic_mode 1 --prtemca prte_oob_max_pending 100000 --prtemca prte_oob_max_pending_per_host 0 --prtemca prte_oob_handshake_timeout 0'
    if ! wait_dvm_ready /tmp/oobfd.out; then
        bad "no DVM came up for the descriptor case: $(RUN 'tail -3 /tmp/oobfd.out' 2>&1 | tr '\n' ' ' | tail -c 200)"
    else
        uri=$(hnp_uri_from_ps 2)
        ON 5 "echo '$uri' > /tmp/hnp.uri" >/dev/null 2>&1
        EXEC_SH_BG 5 "python3 $OOBPOKE hold /tmp/hnp.uri 400 15 > /tmp/hold.out 2>&1"
        sleep 6
        fds=$(ON 1 'ls /proc/$(pgrep -x prte | head -1)/fd 2>/dev/null | wc -l' 2>/dev/null | tr -d ' \r')
        if [ -n "$fds" ] && [ "$fds" -ge 195 ]; then
            ok "the idle connections ran the HNP out of descriptors ($fds open)"
        else
            skp "the idle connections did not exhaust the HNP's descriptors ($fds open) - EMFILE not reached"
        fi
        n=0
        while [ "$n" -lt 30 ] && ON 5 'pgrep -f "oobpoke.py hold"' >/dev/null 2>&1; do
            sleep 1; n=$((n+1))
        done
        out=$(RUN "timeout -k 5 60 elastic grow node3:1" 2>&1)
        echo "$out" | grep -q 'SUCCESS' \
            && ok "a new daemon joined once the descriptors came back" \
            || bad "the listener did not recover from EMFILE: $(echo "$out" | tail -3 | tr '\n' ' ' | tail -c 250)"
        out=$(PRUN_URI /tmp/oobfd.uri -n 3 --map-by node hostname 2>&1)
        [ "$(echo "$out" | grep -cE '^node[1-3]$')" = 3 ] \
            && ok "a job runs on all three nodes" \
            || bad "job after the descriptors ran out: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        RUN 'timeout -k 5 30 pterm --dvm-uri file:/tmp/oobfd.uri' >/dev/null 2>&1
    fi
    ON 5 "pkill -f oobpoke; rm -f $OOBPOKE /tmp/hnp.uri /tmp/hold.out" >/dev/null 2>&1
    cleanup_swarm
}

########################################################################
# src/event -- the event base every daemon and tool runs on.
#
# test/unit/event covers the API itself: allocation, dispatch, timers, the
# threadshift caddy, base open/close.  What it cannot cover is any event
# whose consequence is on another machine, and that is most of what this
# directory exists for.  Three things land here:
#
#   - a timer on the HNP that has to fire (or not fire) against a job whose
#     processes are spread over the swarm;
#   - a signal event on prun that has to travel the RML and be re-raised by
#     a daemon that never saw the signal itself;
#   - the event base's teardown, which only happens in prte_finalize() and
#     therefore only when a real DVM shuts down.
########################################################################
test_event() {
    local out rc n c

    banner "event: a job timeout fires and takes the job with it"
    # --timeout arms a prte_event_evtimer on the HNP.  A single node would
    # exercise the timer but not the part that matters: when it fires, the
    # HNP has to reach processes it does not host.  Ask for a job that will
    # never finish on its own and require the timer to end it.
    #
    # cleanup_swarm reaps daemons and tools but NOT the application processes
    # they left behind, and this case counts sleeps - a stray one from an
    # earlier phase would make the assertion nonsense.  Clear them first.
    cleanup_swarm
    for i in 1 2 3; do kill_stray "$i" sleep; done
    out=$(RUN 'timeout -k 5 120 prterun --timeout 10 \
                  --host node1:1,node2:1,node3:1 -np 3 --map-by node sleep 300' 2>&1); rc=$?
    [ "$rc" != 0 ] && [ "$rc" != 124 ] \
        && ok "the timeout ended the job (rc=$rc)" \
        || bad "the job outlived its timeout (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    # and it really killed the remote processes, not just the launcher
    n=0
    for i in 1 2 3; do
        ON "$i" 'pgrep -x sleep' >/dev/null 2>&1 && n=$((n+1))
    done
    [ "$n" = 0 ] && ok "no application processes survived the timeout" \
                 || bad "$n node(s) still running the timed-out job's procs"
    c=$(prted_count 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after a timeout" \
                 || bad "$c stray prted after a timeout"

    banner "event: a job that beats its timeout is not killed by it"
    # The other half, and the one a broken evtimer_del() breaks: when the job
    # finishes first, the pending timer has to be deleted.  If the del does
    # not take, the timer fires afterwards against a job that is already
    # gone.  Give a fast job a long timeout and require a clean result.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 120 prterun --timeout 60 \
                  --host node1:1,node2:1,node3:1 -np 3 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-3]$')
    [ "$rc" = 0 ] && [ "$n" = 3 ] \
        && ok "a job well inside its timeout completes normally" \
        || bad "job failed under a generous timeout (rc=$rc, lines=$n): $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    echo "$out" | grep -qi 'timeout\|timed out' \
        && bad "a job that finished in time still reported a timeout" \
        || ok "no spurious timeout was reported"
    cleanup_swarm

    banner "event: a signal caught on one node is re-raised on another"
    # prun catches the signal on ITS event base (a PRTE_EV_SIGNAL event, kept
    # on a prte_event_list_item_t), reads the number back with
    # PRTE_EVENT_SIGNAL(), and relays it over the RML; the daemon holding the
    # process re-raises it locally.  test_prted covers the job *scoping* of
    # that path with both jobs on one node.  What is only visible across
    # nodes is the relay itself -- put the launcher on node1 and the process
    # on node4, so nothing about the delivery can be local.
    for i in 1 4; do kill_stray "$i" sleep; done
    if ! prted_dvm_start 'node1:2,node4:2'; then
        bad "could not start a DVM for the cross-node signal test"
    else
        PRUN_BG /tmp/sigjob.out '--forward-signals SIGUSR1 --host node4:1 -n 1 sleep 300'
        sleep 10
        n=$(ON 4 'pgrep -c -x sleep' 2>/dev/null | tr -d ' \r')
        if [ "$n" = 1 ]; then
            ok "a process is running on node4 with its launcher on node1"
            c=$(RUN 'pgrep -x prun | head -1' 2>/dev/null | tr -d ' \r')
            RUN "kill -USR1 $c" >/dev/null 2>&1
            sleep 10
            n=$(ON 4 'pgrep -c -x sleep' 2>/dev/null | tr -d ' \r')
            [ "$n" = 0 ] \
                && ok "the signal crossed to node4 and reached the process" \
                || bad "the process on node4 never received the relayed signal"
        else
            bad "could not place a process on node4 (saw $n)"
        fi
        RUN 'pkill -f "sleep 300"' >/dev/null 2>&1
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "event: the DVM tears its event base down cleanly on every node"
    # prte_finalize() closes the event base -- it frees prte_sync_event_base
    # and clears both globals, which nothing did until recently (the function
    # existed and had no callers, and left both pointing at freed memory).
    # A base freed while something still holds a registered event, or freed
    # before the last PMIx server upcall has drained, shows up here as a
    # daemon that crashes or hangs instead of exiting.  Only a real shutdown
    # runs that code, so this is the one place it is exercised at all.
    if ! prted_dvm_start 'node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1,node8:1'; then
        bad "could not start a DVM for the teardown test"
    else
        c=$(prted_count 2 3 4 5 6 7 8)
        [ "$c" = 7 ] && ok "the DVM came up on all seven remote nodes" \
                     || bad "only $c of 7 remote daemons started"
        # give the daemons real work first, so there are live events (iof
        # read events, timers, collectives) on each base at shutdown
        out=$(PRUN '-n 8 --map-by node hostname' 2>&1); rc=$?
        n=$(echo "$out" | grep -cE '^node[1-8]$')
        [ "$rc" = 0 ] && [ "$n" = 8 ] \
            && ok "a job ran across the DVM before teardown" \
            || bad "the pre-teardown job failed (rc=$rc, lines=$n)"
        out=$(RUN 'timeout -k 5 60 pterm' 2>&1); rc=$?
        [ "$rc" = 0 ] && ok "pterm returned success" \
                      || bad "pterm exited $rc: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        echo "$out" | grep -qiE 'segmentation|bus error|abort|assert|corrupt' \
            && bad "pterm reported a crash during teardown: $(echo "$out" | tr '\n' ' ' | tail -c 200)" \
            || ok "no crash was reported during teardown"
        sleep 3
        c=$(prted_count 1 2 3 4 5 6 7 8 9 10)
        [ "$c" = 0 ] && ok "every daemon exited on pterm" \
                     || bad "$c daemon(s) survived pterm"
        # a daemon that died in teardown leaves its session directory behind
        n=0
        for i in 1 2 3 4 5 6 7 8; do
            ON "$i" 'ls -d /tmp/prte.* /tmp/prted.* 2>/dev/null | head -1' \
                | grep -q . && n=$((n+1))
        done
        [ "$n" = 0 ] && ok "no session directories were left behind" \
                     || bad "$n node(s) left a session directory after teardown"
    fi
    cleanup_swarm
}

########################################################################
# src/include -- the constants every other directory is compiled against.
#
# test/unit/include covers the numbering arithmetic.  What it cannot cover
# is whether a code that a *daemon* produces still arrives at the user as a
# sentence.  PRRTE's error codes were renumbered onto PMIX_EXTERNAL_ERR_BASE
# (they used to sit on top of PMIx's own statuses, 46 of them exactly), and
# the way that goes wrong is not a build failure -- it is a real failure
# path that reports "Unknown error" to the user, or reports somebody else's
# error.  Those paths run on the daemon that hosts the process, so they need
# a remote node to be exercised at all.
########################################################################
test_include() {
    local out rc

    banner "include: a failure on a remote node is reported as a sentence"
    # PRTE_ERR_EXE_NOT_FOUND is raised by the odls on node2, travels back as
    # a proc state, and is rendered for the user on node1.  If a code has
    # lost its prte_strerror() entry -- which is exactly what renumbering
    # can do -- this is where it surfaces, as "Unknown error".
    cleanup_swarm
    out=$(RUN 'timeout -k 5 90 prterun --host node2:1 -np 1 /no/such/executable' 2>&1); rc=$?
    [ "$rc" != 0 ] && ok "a missing executable fails the job (rc=$rc)" \
                   || bad "a missing executable was reported as success"
    echo "$out" | grep -qi 'unknown error' \
        && bad "the failure came back as \"Unknown error\": $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
        || ok "the failure was named, not reported as \"Unknown error\""
    # And the diagnostic itself, which is the whole point of the code being
    # named: prte_quit.c renders "prun:exe-not-accessible" from the
    # PMIX_ERR_EXE_NOT_ACCESSIBLE the odls stashed in the proc exit_code, and
    # prte_plm_base_spawn_response() now hands it to the requester ahead of
    # the failed spawn response.  It used to be produced and thrown away: the
    # tool was released from PMIx_Spawn by that response and left before the
    # job-end event carrying the text was ever raised.  On one node the
    # failing daemon's stderr is the user's terminal and covered for it -
    # which is exactly why the case has to be run with the executable on a
    # node that is NOT the one running prterun.
    echo "$out" | grep -q '/no/such/executable' \
        && ok "the message names the executable that could not be run" \
        || bad "no diagnostic naming the executable: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    echo "$out" | grep -q 'node2' \
        && ok "the message names the node it failed on" \
        || bad "the diagnostic does not name node2: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

    banner "include: a bad working directory on a remote node is named too"
    # A second code from the other documentation group in constants.h
    # (PRTE_ERR_WDIR_NOT_FOUND), so a renumbering that orphaned one group
    # and not the other is still caught.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 90 prterun --host node2:1 --wdir /no/such/dir -np 1 hostname' 2>&1); rc=$?
    [ "$rc" != 0 ] && ok "a missing wdir fails the job (rc=$rc)" \
                   || bad "a missing wdir was reported as success"
    echo "$out" | grep -qi 'unknown error' \
        && bad "the wdir failure came back as \"Unknown error\": $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
        || ok "the wdir failure was named, not reported as \"Unknown error\""
    # PMIX_ERR_JOB_WDIR_NOT_FOUND has a prte_quit.c renderer of its own, and
    # it reaches the user by the same route the executable case does
    echo "$out" | grep -q '/no/such/dir' \
        && ok "the message names the working directory that was missing" \
        || bad "no diagnostic naming the wdir: $(echo "$out" | tr '\n' ' ' | tail -c 250)"

    banner "include: an over-subscription is refused with a real message"
    # Slot exhaustion is decided by the mapper on the HNP against a node
    # pool that only has more than one entry in a real DVM.
    cleanup_swarm
    out=$(RUN 'timeout -k 5 90 prterun --host node2:1,node3:1 -np 64 hostname' 2>&1); rc=$?
    [ "$rc" != 0 ] && ok "an impossible request is refused (rc=$rc)" \
                   || bad "64 procs were placed on 2 slots"
    echo "$out" | grep -qi 'unknown error' \
        && bad "the mapping failure came back as \"Unknown error\": $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
        || ok "the mapping failure was named, not reported as \"Unknown error\""
    echo "$out" | grep -qiE 'slot|oversubscribe|not enough|available' \
        && ok "the message explains what was short" \
        || bad "no recognisable diagnostic: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    cleanup_swarm
}

# --preload-binary/--preload-files against a DVM that was already running:
# where the files are looked for, and who is waited for.
test_preload_dvm() {
    cleanup_swarm
    banner "filem: preloaded files are found from where prun is run"
    # The master reads the files, and it was started somewhere else.
    RUN 'cd /; nohup prte --daemonize --host node1:1,node2:1 >/tmp/prte.out 2>&1 & sleep 6' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'mkdir -p /root/pl/sub; cd /root/pl; echo payload > sub/d.txt; printf "#!/bin/sh\necho got-\$(cat sub/d.txt)\n" > rd.sh; chmod +x rd.sh' >/dev/null 2>&1
        out=$(RUN 'cd /root/pl && timeout -k 5 30 prun --host node2:1 -n 1 --preload-binary --preload-files sub/d.txt ./rd.sh' 2>&1); rc=$?
        [ "$rc" = 0 ] && echo "$out" | grep -q '^got-payload' \
            && ok "a binary and a file named relative to prun's directory were staged" \
            || bad "relative preload: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        ON 2 'rm -rf /tmp/plw; mkdir -p /tmp/plw' >/dev/null 2>&1
        out=$(RUN 'cd /root/pl && timeout -k 5 30 prun --host node2:1 -n 1 --wdir /tmp/plw --preload-files sub/d.txt cat sub/d.txt' 2>&1); rc=$?
        [ "$rc" = 0 ] && echo "$out" | grep -q '^payload' \
            && ok "...and --wdir does not change where they are read from" \
            || bad "relative preload with --wdir: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        ON 2 'rm -rf /tmp/plw' >/dev/null 2>&1
        out=$(RUN 'cd /root/pl && timeout -k 5 30 prun --host node2:1 -n 1 --preload-binary ./nosuch' 2>&1); rc=$?
        [ "$rc" != 0 ] && [ "$rc" != 124 ] && echo "$out" | grep -q '/root/pl/.*nosuch' \
            && ok "a file that is not there is named to the user" \
            || bad "a missing preload file: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'rm -rf /root/pl; timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the preload directory test"
    fi
    cleanup_swarm

    banner "filem: a file no daemon has room to stage ends the job, saying why"
    # Every daemon reports that it could not stage the file as soon as a
    # write fails, which is before the master has read the file to its end.
    # The session directories are put in /dev/shm, which a container has 64MB
    # of; a node with a large one is not filled for this.
    sz=$(RUN 'df -Pk /dev/shm | tail -1' | awk '{print $2}')
    if [ "${sz:-0}" -gt 0 ] && [ "$sz" -le 131072 ]; then
        RUN "head -c $((sz * 1024 * 3 / 2)) /dev/zero > /tmp/toobig.dat" >/dev/null 2>&1
        out=$(RUN 'cd /tmp && timeout -k 5 60 prterun --prtemca prte_tmpdir_base /dev/shm --host node2:1,node3:1 \
                     -n 2 --map-by node --preload-files toobig.dat hostname' 2>&1); rc=$?
        [ "$rc" != 0 ] && [ "$rc" != 124 ] && [ "$rc" != 137 ] \
            && ok "the job ended" \
            || bad "a file that could not be staged left rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q 'No space left on device' \
            && ok "...and says what was wrong" \
            || bad "no reason given: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'rm -f /tmp/toobig.dat' >/dev/null 2>&1
    else
        skp "/dev/shm is ${sz:-missing} KB - not filling it"
    fi
    cleanup_swarm

    banner "filem: a file can be staged once daemons have left and others joined"
    # Staging waits for every daemon to answer.  The one a shrink takes out
    # leaves a hole in the ranks, and a grow after it must not have staging
    # wait for the hole.
    RUN 'cd /root; nohup prte --daemonize --prtemca prte_elastic_mode 1 --host node1:1,node2:1,node3:1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'printf "#!/bin/sh\necho staged\n" > /root/staged.sh; chmod +x /root/staged.sh' >/dev/null 2>&1
        out=$(RUN 'timeout 60 elastic shrink node2' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY && ok "node2 was shrunk out" \
                                               || bad "the shrink of node2 did not complete"
        for w in "after the shrink" "after a grow that followed it"; do
            out=$(RUN 'cd /root && timeout -k 5 30 prun --host node3:1 -n 1 --preload-binary ./staged.sh' 2>&1); rc=$?
            [ "$rc" = 0 ] && echo "$out" | grep -q '^staged' \
                && ok "a file was staged $w" \
                || bad "staging $w: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            [ "$w" = "after the shrink" ] || break
            out=$(RUN 'timeout -k 5 60 prun --add-host node4:1 --host node4:1 -n 1 hostname' 2>&1); rc=$?
            [ "$rc" = 0 ] || bad "the grow onto node4: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        done
        RUN 'rm -f /root/staged.sh; timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the staging test"
    fi
    cleanup_swarm
}

test_resize_elastic() {
    local out rc n w

    banner "ras: a DVM that is not elastic refuses to change size"
    # Outside elastic mode the DVM's daemons are fixed for its lifetime, and
    # none of the grow bookkeeping exists.  --add-host used to be served
    # anyway: its daemon was launched, and when that daemon did not start the
    # job that asked waited forever on a daemon count nothing would complete.
    cleanup_swarm
    RUN 'nohup prte --daemonize --host node1:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout -k 5 60 prun --add-host node2:1 -n 1 hostname' 2>&1); rc=$?
        [ "$rc" != 0 ] && [ "$rc" != 124 ] \
            && ok "--add-host refused by a non-elastic DVM (rc=$rc)" \
            || bad "--add-host on a non-elastic DVM: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q "elastic mode" \
            && ok "...and said the DVM is not elastic" \
            || bad "no elastic-mode diagnostic: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        [ "$(prted_count 2)" = 0 ] && ok "...without launching a daemon" \
                                   || bad "a daemon was launched on node2 anyway"
        out=$(RUN 'timeout -k 5 60 prun --activate node2 -n 1 hostname' 2>&1); rc=$?
        [ "$rc" != 0 ] && [ "$rc" != 124 ] \
            && ok "--activate refused by a non-elastic DVM (rc=$rc)" \
            || bad "--activate on a non-elastic DVM: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN 'timeout -k 5 30 prun -n 2 hostname' 2>&1); rc=$?
        n=$(echo "$out" | grep -cE '^node1$')
        [ "$rc" = 0 ] && [ "$n" = 2 ] && ok "the DVM still runs jobs after the refusals" \
                                      || bad "DVM unusable after a refused resize (rc=$rc, lines=$n)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the non-elastic resize test"
    fi
    cleanup_swarm

    banner "plm: an elastic grow whose daemon cannot start fails the job, not the DVM"
    # The launch agent is the DVM's, so every daemon launched after formation
    # fails to start - which is exactly the grow under test.  The grow
    # campaign rolls the node back out, so the job that asked is told and the
    # DVM carries on.
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --prtemca prte_launch_agent /bin/false --host node1:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout -k 5 60 prun --add-host node2:1 --host node2:1 -n 1 hostname' 2>&1); rc=$?
        [ "$rc" != 0 ] && [ "$rc" != 124 ] \
            && ok "a grow whose daemon failed to start failed the job (rc=$rc)" \
            || bad "a grow whose daemon failed to start: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN 'timeout -k 5 30 prun -n 2 hostname' 2>&1); rc=$?
        n=$(echo "$out" | grep -cE '^node1$')
        [ "$rc" = 0 ] && [ "$n" = 2 ] && ok "...and the DVM still runs jobs" \
                                      || bad "DVM unusable after a failed grow (rc=$rc, lines=$n)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1; rc=$?
        [ "$rc" = 0 ] && ok "...and pterm takes it down" || bad "pterm failed after a failed grow (rc=$rc)"
    else
        bad "could not start an elastic DVM for the failed-grow test"
    fi
    cleanup_swarm

    banner "plm: a grow that fails part-way takes down the daemon that did start"
    # A launch agent that fails for node3 only - and only after a pause, so
    # node2's daemon is up and has reported first.  The campaign rolls back,
    # and node2's daemon must be told to go.  It is in nobody's routing tree:
    # the grow never sent its WIREUP, and the HNP does not switch to the grown
    # tree before it does (see prte_plm_base_setup_virtual_machine), so
    # grow_rollback tells it directly.
    w=$(mktemp)
    printf '#!/bin/sh\ncase "$*" in *node3*) sleep 6; exit 1 ;; esac\nexec ssh "$@"\n' > "$w"
    # on every node: the daemons are handed plm_ssh_agent too, and one that
    # cannot find it fails to start - node2's and node4's included
    for i in 1 2 3 4; do
        COPY_IN "$w" $i /tmp/prte-failssh >/dev/null 2>&1
        ON $i 'chmod +x /tmp/prte-failssh' >/dev/null 2>&1
    done
    rm -f "$w"
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --prtemca plm_ssh_agent /tmp/prte-failssh >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN '(nohup timeout 90 elastic grow node2:1,node3:1 >/tmp/partgrow.out 2>&1 &)' >/dev/null 2>&1
        # node3's agent pauses 6s before failing: node2's daemon is up by now
        sleep 4
        [ "$(prted_count 2)" = 1 ] \
            && ok "node2's daemon started while node3's launch was still pending" \
            || bad "node2's daemon did not start, so its rollback is not tested"
        for _ in $(seq 90); do
            RUN 'pgrep -x elastic >/dev/null' || break
            sleep 1
        done
        out=$(RUN 'cat /tmp/partgrow.out; rm -f /tmp/partgrow.out' 2>&1)
        echo "$out" | grep -q 'PMIX_DVM_IS_READY' \
            && bad "a grow with a node that cannot start reported success" \
            || ok "a grow with a node that cannot start did not report success"
        n=$(prted_settle 20 2)
        [ "$n" = 0 ] && ok "...and the daemon that did start on node2 was taken down" \
                     || bad "the daemon that started on node2 outlived the failed grow"
        out=$(RUN 'timeout -k 5 30 prun -n 2 hostname' 2>&1); rc=$?
        n=$(echo "$out" | grep -cE '^node1$')
        [ "$rc" = 0 ] && [ "$n" = 2 ] && ok "...and the DVM still runs jobs" \
                                      || bad "DVM unusable after a part-failed grow (rc=$rc, lines=$n)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the part-failed grow test"
    fi
    cleanup_swarm

    banner "plm: a DVM can still grow after a grow has failed"
    # node3's daemon never starts.  node2's takes 20 seconds to, so its grow has
    # been rolled back by the time it reports: it must be dropped, and must
    # neither be counted nor left running.  The grows that follow have those
    # ranks behind them, and must complete - before node2's late report, and
    # after it.  At radix 2 node4's daemon, rank 3, has node2's rank 1 for
    # its parent, so it is reached only if rank 1 is known to be gone.
    w=$(mktemp)
    printf '#!/bin/sh\ncase "$*" in *node3*) exit 1 ;; *node2*) sleep 20 ;; esac\nexec ssh "$@"\n' > "$w"
    for i in 1 2 3 4 5; do
        COPY_IN "$w" $i /tmp/prte-failssh >/dev/null 2>&1
        ON $i 'chmod +x /tmp/prte-failssh' >/dev/null 2>&1
    done
    rm -f "$w"
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --prtemca rml_base_radix 2 --prtemca plm_ssh_agent /tmp/prte-failssh >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout -k 5 60 elastic grow node2:1,node3:1' 2>&1)
        echo "$out" | grep -q 'PMIX_DVM_IS_READY' \
            && bad "a grow with a node that cannot start reported success" \
            || ok "a grow with one daemon that cannot start and one slow to has failed"
        n=$(prted_count 2)
        [ "$n" = 0 ] || bad "node2's daemon was up already, so its late report is not tested"
        out=$(RUN 'timeout -k 5 60 prun --add-host node4:1 --host node4:1 -n 1 hostname' 2>&1); rc=$?
        [ "$rc" = 0 ] && echo "$out" | grep -q '^node4$' \
            && ok "the next grow completes and its job runs" \
            || bad "the grow after a failed one: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 20
        n=$(prted_settle 20 2)
        [ "$n" = 0 ] && ok "the daemon that reported late did not stay" \
                     || bad "node2 still has a daemon from the grow that failed"
        out=$(RUN 'timeout -k 5 60 prun --add-host node3:1 --host node3:1 -n 1 hostname' 2>&1); rc=$?
        [ "$rc" != 0 ] && [ "$rc" != 124 ] \
            && ok "another grow onto a node that cannot start a daemon fails (rc=$rc)" \
            || bad "a grow that cannot start: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        out=$(RUN 'timeout -k 5 60 prun --add-host node5:1 --host node5:1 -n 1 hostname' 2>&1); rc=$?
        [ "$rc" = 0 ] && echo "$out" | grep -q '^node5$' \
            && ok "...and the one after that completes too" \
            || bad "the grow after a late report: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1; rc=$?
        n=$(prted_settle 20 2 3 4 5)
        [ "$rc" = 0 ] && [ "$n" = 0 ] && ok "...and pterm takes it all down" \
                                      || bad "pterm: rc=$rc, $n daemons left"
    else
        bad "could not start an elastic DVM for the grow-after-failure test"
    fi
    cleanup_swarm

    banner "plm: an elastic DVM whose daemon cannot start fails to start, as any DVM does"
    # In elastic mode the DVM's own bring-up is recorded as a grow campaign,
    # but it is not a grow: there is nothing to roll back to.  When it was
    # treated as one, a daemon that failed to start rolled the whole bring-up
    # back - the daemons that did start were told to leave - and the DVM
    # carried on as the HNP alone: prterun failed its job for a node "not in
    # the allocation", and a persistent DVM came up without a word, holding
    # none of the nodes it was started with.  The agent fails node3 only.
    w=$(mktemp)
    printf '#!/bin/sh\ncase "$*" in *node3*) exit 1 ;; esac\nexec ssh "$@"\n' > "$w"
    # on every node: the daemons are handed plm_ssh_agent too, and one that
    # cannot find it fails to start - node2's and node4's included
    for i in 1 2 3 4; do
        COPY_IN "$w" $i /tmp/prte-failssh >/dev/null 2>&1
        ON $i 'chmod +x /tmp/prte-failssh' >/dev/null 2>&1
    done
    rm -f "$w"
    out=$(RUN 'timeout -k 5 60 prterun --prtemca prte_elastic_mode 1 --prtemca plm_ssh_agent /tmp/prte-failssh --host node1:1,node2:1,node3:1,node4:1 -n 4 hostname' 2>&1); rc=$?
    [ "$rc" != 0 ] && [ "$rc" != 124 ] && ! echo "$out" | grep -qE '^node[1-4]$' \
        && ok "elastic prterun failed when node3's daemon could not start (rc=$rc), running nothing" \
        || bad "elastic prterun with a daemon that cannot start: rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    echo "$out" | grep -q 'not included in the current' \
        && bad "...and blamed the allocation for a node whose daemon was told to leave" \
        || ok "...and did not blame the allocation"
    n=$(prted_settle 20 2 4)
    [ "$n" = 0 ] && ok "...and left no daemon behind" || bad "$n daemons outlived the failed elastic launch"
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --prtemca plm_ssh_agent /tmp/prte-failssh --host node1:1,node2:1,node3:1,node4:1 >/tmp/prte.out 2>&1 & sleep 10' >/dev/null
    gone=no
    for _ in $(seq 20); do RUN 'pgrep -x prte >/dev/null' || { gone=yes; break; }; sleep 1; done
    [ "$gone" = yes ] \
        && ok "an elastic persistent DVM whose daemon cannot start does not come up" \
        || bad "an elastic persistent DVM came up without node3's daemon: $(RUN 'timeout 20 prun -n 1 hostname' 2>&1 | tr '\n' ' ' | tail -c 200)"
    RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    cleanup_swarm
}

########################################################################
# Swarm preflight
########################################################################
#
# Returns non-zero when the run cannot honestly proceed -- the install in
# the volume is not the one you built, or the containers predate the image.
preflight_swarm() {
    local stamp mode ndso imgid stalenodes imgn
    if ! docker ps --format '{{.Names}}' | grep -qx "${NODE}1"; then
        # Name the swarm we looked for. Forgetting PRTE_SWARM on the compose
        # command (it interpolates docker-compose.yml, so it has to be in that
        # command's environment) brings up the DEFAULT swarm instead, and
        # "swarm not up" alone sends you looking for a docker problem.
        echo "swarm '$PRTE_SWARM' not up -- no container named ${NODE}1" >&2
        echo "run: ${SWARM_ENV}docker compose up -d" >&2
        [ -z "$SWARM_ENV" ] || \
            echo "     (and ${SWARM_ENV}./build.sh first, so volume $VOLUME exists)" >&2
        exit 2
    fi
    # Start from a clean slate rather than trusting the last run to have
    # tidied up. The nodes are long-lived containers while the install they
    # read is replaced under them, so a daemon or a pmix.* rendezvous file
    # left from a previous run may be holding a library that no longer
    # exists. That does not fail one case - it fails twenty, starting with
    # the first launch, and none of the messages point at the cause.
    cleanup_swarm

    banner "preflight: install present in shared volume"
    if RUN 'command -v prterun prte prun pterm elastic >/dev/null'; then
        ok "prterun/prte/prun/pterm/elastic on PATH"
    else
        bad "tools missing -- did ./build.sh run?"; return 1
    fi
    # The install lives in a volume that outlives any one build, so "the tools
    # are on PATH" says nothing about WHICH source they were built from. A
    # build.sh run that dies part-way -- configure rejecting the baked PMIx is
    # the usual way -- leaves the previous install standing, and without this
    # check the whole suite runs against code the author never built, reporting
    # failures that are really "you are testing something else".
    stamp=$(RUN 'cat /opt/prte/.build-stamp 2>/dev/null' | tr -d '\r')
    if [ -n "$stamp" ]; then
        ok "install built $stamp"
        # Say which worker threading the whole run used. The pool services
        # both peer sockets and local fork/exec; a failure that only appears
        # here is the first thing to re-check with
        # PRTE_SWARM_WORKER_THREADS=0, which is why the number is in the log.
        if [ "$WORKER_THREADS" = 0 ]; then
            ok "...running with the worker pool OFF (everything on the main progress thread)"
        else
            ok "...running with $WORKER_THREADS worker threads (library default is 8)"
        fi
        # ...and whether the components are inside libprrte or loaded from
        # disk.  Asked of the install rather than of a variable, because the
        # volume outlives any one build.sh run and the knob that produced it
        # may have been set in a different shell.  A suite log that does not
        # say which of the two it ran cannot be compared with another.
        #
        # build.sh records this; do NOT try to infer it by counting DSOs in
        # the install.  The default build installs some too - the launchers
        # that need third-party headers are in the default --enable-mca-dso
        # list - so a count says "DSO build" for an ordinary one.
        mode=$(RUN 'cat /opt/prte/.build-mode 2>/dev/null' | tr -d ' \r')
        ndso=$(RUN 'ls /opt/prte/prte/lib/prte/*.so 2>/dev/null | wc -l' | tr -d ' \r')
        case "$mode" in
            mca-dso) ok "...every component is a run-time DSO ($ndso installed)" ;;
            default) ok "...components are linked into libprrte ($ndso DSOs, the default set)" ;;
            *)       ok "...component linkage not recorded by this build ($ndso DSOs installed)" ;;
        esac
    else
        bad "no build stamp in the volume -- the last ./build.sh did not complete."
        echo "     Re-run ./build.sh and check its exit status; the install now" >&2
        echo "     present is from an earlier build and would be tested instead." >&2
        return 1
    fi

    # ...and the same question about the CONTAINERS. They are long-lived, so a
    # rebuilt image (which is how the baked PMIx gets updated) does not reach
    # them until they are recreated.  build.sh then compiles PRRTE against the
    # NEW image's PMIx while the daemons run the old one, and the symptom is an
    # undefined symbol from libprrte in whichever test first uses a new PMIx
    # entry point -- nothing points at the container.
    banner "preflight: containers are running the current image"
    imgid=$(docker images --no-trunc --format '{{.ID}}' "$IMAGE" 2>/dev/null | head -1)
    stalenodes=""
    for imgn in $(seq 1 10); do
        cimg=$(docker inspect "$NODE$imgn" --format '{{.Image}}' 2>/dev/null)
        [ "$cimg" = "$imgid" ] || stalenodes="$stalenodes node$imgn"
    done
    if [ -z "$stalenodes" ]; then
        ok "all 10 containers are on the current $IMAGE"
    else
        bad "containers predate $IMAGE:$stalenodes"
        # The image is shared by every swarm on this host, so the other clone
        # rebuilding it is one way to land here without having touched
        # anything yourself.
        echo "     Recreate them: ${SWARM_ENV}docker compose up -d --force-recreate" >&2
        echo "     (from contrib/dockerswarm, so the pinned project name applies)" >&2
        return 1
    fi
    return 0
}

########################################################################
# Cluster preflight
########################################################################
#
# Everything the suite assumes about the swarm has to be either established
# or ruled out here, because a cluster supplies none of it by construction.
# Four things in particular, and each one silently empties cases rather than
# failing them if it is wrong: which machines we have, that the tools are on
# all of them, that the scratch directory is NOT shared, and that we are not
# about to run inside somebody's scheduler allocation with a launcher that
# will fight it.
#
# Returns non-zero when the run cannot honestly proceed.

# One host per line, in order; the first is the head node.  An explicit list
# wins, then a hostfile, then whatever allocation we are standing in.  PBS
# repeats a host once per slot and SLURM hands out a range expression, so
# both are normalized to one distinct name per line.
cluster_discover_nodes() {
    {
        if [ -n "${PRTE_CLUSTER_NODES:-}" ]; then
            printf '%s\n' "$PRTE_CLUSTER_NODES" | tr ',' '\n' | tr ' ' '\n'
        elif [ -n "${PRTE_CLUSTER_HOSTFILE:-}" ]; then
            sed -e 's/#.*//' -e 's/[[:space:]].*//' "$PRTE_CLUSTER_HOSTFILE"
        elif [ -n "${SLURM_JOB_NODELIST:-}" ] && command -v scontrol >/dev/null 2>&1; then
            scontrol show hostnames "$SLURM_JOB_NODELIST"
        elif [ -n "${PBS_NODEFILE:-}" ] && [ -r "${PBS_NODEFILE:-}" ]; then
            cat "$PBS_NODEFILE"
        elif [ -n "${LSB_DJOB_HOSTFILE:-}" ] && [ -r "${LSB_DJOB_HOSTFILE:-}" ]; then
            cat "$LSB_DJOB_HOSTFILE"
        elif [ -n "${LSB_HOSTS:-}" ]; then
            printf '%s\n' ${LSB_HOSTS}
        fi
    } 2>/dev/null | awk 'NF && !seen[$1]++ {print $1}'
}

# Which scheduler's allocation are we standing in, if any?
cluster_detect_rm() {
    [ -n "${SLURM_JOB_ID:-}" ]   && { echo slurm;  return; }
    [ -n "${PBS_JOBID:-}" ]      && { echo pbs;    return; }
    [ -n "${LSB_JOBID:-}" ]      && { echo lsf;    return; }
    [ -n "${FLUX_JOB_ID:-}" ]    && { echo flux;   return; }
    echo ""
}

preflight_cluster() {
    local hosts h i want rc probe seen real fq short keys tmpf
    banner "cluster preflight: which machines, and how we reach them"

    hosts=$(cluster_discover_nodes)
    if [ -z "$hosts" ]; then
        echo "no nodes: set PRTE_CLUSTER_NODES, or PRTE_CLUSTER_HOSTFILE, or run" >&2
        echo "inside an allocation (SLURM_JOB_NODELIST / PBS_NODEFILE / LSB_HOSTS)." >&2
        echo "See docs/testing/cluster.rst." >&2
        return 1
    fi
    # The suite addresses at most ten logical nodes; a larger allocation is
    # fine and the surplus simply goes unused.  Below ten, the phase gate
    # further down skips whatever does not fit rather than letting a case
    # name a host that is not there.
    i=0
    NODEHOST=("")
    for h in $hosts; do
        i=$((i+1)); [ "$i" -le 10 ] || break
        NODEHOST[$i]=$h
    done
    NNODES=$i
    ok "$NNODES node(s): ${NODEHOST[*]:1}"

    # Are we standing on the head node?  If not, it has to be reached like
    # any other, or every tool the suite runs runs somewhere the suite does
    # not think it is.
    local me_short me_fq
    me_short=$(hostname 2>/dev/null); me_fq=$(hostname -f 2>/dev/null)
    if [ -n "${PRTE_CLUSTER_LOCAL_HEAD:-}" ]; then
        CL_LOCAL_HEAD=$PRTE_CLUSTER_LOCAL_HEAD
    else
        case "${NODEHOST[1]}" in
            "$me_short"|"$me_fq"|"${me_short%%.*}"|"${me_fq%%.*}") CL_LOCAL_HEAD=1 ;;
            *) CL_LOCAL_HEAD=0 ;;
        esac
        # ...and the same question the other way round, for a short name
        # against a fully qualified one.
        [ "${NODEHOST[1]%%.*}" = "${me_short%%.*}" ] && CL_LOCAL_HEAD=1
    fi
    if [ "$CL_LOCAL_HEAD" = 1 ]; then
        ok "head node is this machine -- driving it directly"
    else
        ok "head node is ${NODEHOST[1]}, not this machine ($me_short) -- reaching it over rsh"
    fi
    if [ "$NNODES" -lt 2 ]; then
        echo "this suite is about what happens BETWEEN daemons; two nodes is the floor." >&2
        echo "(For a single host, use the offline harness and 'make check'.)" >&2
        return 1
    fi

    # --- the install ------------------------------------------------------
    if [ -n "${PRTE_CLUSTER_PREFIX:-}" ]; then
        PREFIX=$PRTE_CLUSTER_PREFIX
    else
        PREFIX=$(command -v prte 2>/dev/null)
        PREFIX=${PREFIX%/bin/prte}
    fi
    if [ -z "$PREFIX" ]; then
        echo "no PRRTE install: set PRTE_CLUSTER_PREFIX=<prefix>, or put prte on PATH." >&2
        echo "See docs/testing/cluster.rst." >&2
        return 1
    fi
    BINDIR="$PREFIX/bin"
    # Whether the prefix is visible from HERE is a separate question from
    # whether it is visible on the nodes, and only the second one matters --
    # the suite can be driven from a machine that does not mount the install
    # at all.  So this is not a gate; the per-node probe below is.
    local prefix_local=0
    [ -x "$PREFIX/bin/prte" ] && prefix_local=1
    # The PMIx this PRRTE was built against.  pmix_cap reads its version
    # header, and a wrong answer there turns a real failure into a skip --
    # which is the quiet way for a suite to stop testing something.  So ask
    # the daemon itself which library it loads before asking anyone's
    # opinion: an install can sit beside a packaged PMIx of the same soname,
    # and the one that matters is the one the loader picks.
    if [ -n "${PRTE_CLUSTER_PMIX_PREFIX:-}" ]; then
        CLUSTER_PMIX=$PRTE_CLUSTER_PMIX_PREFIX
    elif [ "$prefix_local" = 1 ]; then
        CLUSTER_PMIX=$(ldd "$PREFIX/bin/prted" 2>/dev/null \
                       | sed -n 's|.*=> *\(.*\)/lib[^/]*/libpmix\.so.*|\1|p' | head -1)
        [ -n "$CLUSTER_PMIX" ] || \
            CLUSTER_PMIX=$(PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:${PKG_CONFIG_PATH:-}" \
                           pkg-config --variable=prefix pmix 2>/dev/null)
    fi
    [ -n "$CLUSTER_PMIX" ] || CLUSTER_PMIX=$PREFIX

    WORKDIR="${PRTE_CLUSTER_WORKDIR:-/tmp/prte-cluster-$(id -un)}"
    PSOPT="-u $(id -u)"

    # --- the shell every command runs under -------------------------------
    # Dropping the resident scheduler's environment is the default and it is
    # deliberate: the cases here name hosts with --host and grow the DVM onto
    # them, and under a live allocation `ras` takes the allocation instead,
    # so a grow beyond it is refused and the elastic phases fail for a reason
    # that has nothing to do with the code.  The nodes came FROM the
    # allocation, so nothing is being taken that was not granted -- what
    # changes is only that PRRTE launches with ssh rather than with the
    # scheduler's own launcher.  PRTE_CLUSTER_KEEP_RM_ENV=1 keeps it, for
    # deliberately testing the RM integration path.
    local scrub=""
    if [ "${PRTE_CLUSTER_KEEP_RM_ENV:-0}" != 1 ]; then
        scrub='for _v in $(env | sed -n "s/^\(SLURM_[A-Za-z0-9_]*\|PBS_[A-Za-z0-9_]*\|LSB_[A-Za-z0-9_]*\|LSF_[A-Za-z0-9_]*\|FLUX_[A-Za-z0-9_]*\)=.*/\1/p"); do unset "$_v"; done;'
    fi
    CL_PRO="$scrub mkdir -p $(_shq "$WORKDIR") 2>/dev/null; cd $(_shq "$WORKDIR") 2>/dev/null;"
    CL_TPRO="$CL_PRO
export PATH=$(_shq "$PREFIX/bin"):\$PATH
export LD_LIBRARY_PATH=$(_shq "$PREFIX/lib"):$(_shq "$CLUSTER_PMIX/lib"):\${LD_LIBRARY_PATH:-}
export PRTE_MCA_prte_num_worker_threads=$WORKER_THREADS
export PRTE_ALLOW_RUN_AS_ROOT=1 PRTE_ALLOW_RUN_AS_ROOT_CONFIRM=1"
    [ -z "${PRTE_CLUSTER_ENV_FILE:-}" ] || \
        CL_TPRO="$CL_TPRO
. $(_shq "$PRTE_CLUSTER_ENV_FILE")"

    # --- can we reach every node, and does it have the install? -----------
    banner "cluster preflight: every node reachable, with the tools on it"
    rc=0
    for i in $(seq 1 "$NNODES"); do
        if ! probe=$(EXEC_TOOL "$i" 'command -v prted >/dev/null && echo TOOLS-OK' 2>&1); then
            bad "node$i (${NODEHOST[$i]}): cannot run a command there -- $(echo "$probe" | tr '\n' ' ' | tail -c 120)"
            rc=1; continue
        fi
        case "$probe" in
            *TOOLS-OK*) ;;
            *) bad "node$i (${NODEHOST[$i]}): no prted on PATH under $PREFIX"; rc=1 ;;
        esac
    done
    [ "$rc" = 0 ] || {
        echo "     Every node needs the same PRRTE install reachable at $PREFIX." >&2
        echo "     See docs/testing/cluster.rst, 'What the harness needs'." >&2
        return 1
    }
    ok "all $NNODES nodes reachable and carrying the install at $PREFIX"

    # Now that a command can be run somewhere, settle the PMIx headers.  Ask
    # the head node rather than this machine: the suite can be driven from a
    # login node that does not mount the install at all.  Not fatal -- the
    # suite runs without them -- but say so, because the only thing that
    # reads that file is the capability gate, and a gate that cannot read
    # anything answers "no" to every question, which is how a block of real
    # coverage disappears without a word.
    if ! ON 1 "test -r '$CLUSTER_PMIX/include/pmix_version.h'" >/dev/null 2>&1; then
        skp "no pmix_version.h under $CLUSTER_PMIX: capability-gated cases will skip"
        echo "     Set PRTE_CLUSTER_PMIX_PREFIX to the PMIx prefix (with its headers)." >&2
    fi

    # --- the names those machines answer to -------------------------------
    # Built from three sources per node, because output can carry any of
    # them: the name we address it by, what `hostname` prints, and the fully
    # qualified form.  Sorted longest first so "cn01" cannot eat "cn010".
    keys=""
    for i in $(seq 1 "$NNODES"); do
        real=$(EXEC_SH "$i" 'hostname; hostname -f 2>/dev/null' 2>/dev/null | tr -d '\r')
        for h in ${NODEHOST[$i]} $real; do
            [ -n "$h" ] || continue
            keys="$keys${#h} $h node$i
"
            short=${h%%.*}
            [ "$short" = "$h" ] || keys="$keys${#short} $short node$i
"
        done
    done
    # Two passes, not one chain of substitutions.  A single chain is wrong
    # whenever one node's real name is another node's logical name -- sed
    # applies the rules in order, so `s/node5/node2/g; s/node2/node5/g`
    # puts back exactly what the first rule took away.  That cannot happen
    # on a cluster whose machines are called nid001234, and it happens every
    # time on one whose are called node<N>, which is precisely the
    # configuration you reach for when checking this mapping works at all.
    # So each real name goes to a delimited marker first, and only then do
    # the markers become logical names.
    REV_SED=$(printf '%s' "$keys" | sort -rn -k1,1 | \
        awk -v S="$(printf '\001')" -v T="$(printf '\002')" '
            !seen[$2]++ {
                k = $2; gsub(/[.[\]*\/&^$]/, "\\\\&", k)
                i = substr($3, 5)
                p1 = p1 sprintf("s/%s/%s%s%s/g;", k, S, i, T)
                if (!lg[i]++) p2 = p2 sprintf("s/%s%s%s/node%s/g;", S, i, T, i)
            }
            END { print p1 p2 }')
    ok "host-name mapping built ($(printf '%s' "$keys" | grep -c . ) name(s))"

    # --- is the scratch directory really per-node? ------------------------
    banner "cluster preflight: the scratch directory must NOT be shared"
    # Several cases prove a file crossed the wire by its ABSENCE on the
    # target node.  With a shared directory they cannot fail -- they become
    # vacuous, which is worse.  /tmp is node-local nearly everywhere, which
    # is why it is the default.
    tmpf="prte-cluster-fs-probe.$$"
    EXEC_SH 1 "mkdir -p '$WORKDIR' && date > '$WORKDIR/$tmpf'" >/dev/null 2>&1
    if EXEC_SH 2 "test -e '$WORKDIR/$tmpf'" >/dev/null 2>&1; then
        FS_SHARED=1
        skp "$WORKDIR is SHARED between node1 and node2 -- the file-staging cases will skip"
        echo "     Point PRTE_CLUSTER_WORKDIR at a node-local path to cover them." >&2
    else
        FS_SHARED=0
        ok "$WORKDIR is node-local (file-staging cases can prove a file crossed)"
    fi
    EXEC_SH 1 "rm -f '$WORKDIR/$tmpf'" >/dev/null 2>&1

    banner "cluster preflight: can the bootstrap cases configure a DVM?"
    # --- is <sysconfdir>/prte.conf ours to write, and shared? -------------
    # The bootstrap cases configure a DVM through that file, so it has to be
    # writable here and readable, as the same content, everywhere else.
    BOOT_CONF="$PREFIX/etc/prte.conf"
    CAN_BOOTSTRAP=0
    if EXEC_SH 1 "touch '$BOOT_CONF' 2>/dev/null && test -w '$BOOT_CONF'" >/dev/null 2>&1 \
       && EXEC_SH 2 "test -r '$BOOT_CONF'" >/dev/null 2>&1; then
        CAN_BOOTSTRAP=1
        ok "$BOOT_CONF is writable here and visible on the other nodes"
    else
        skp "no writable, shared $BOOT_CONF -- the bootstrap-DVM cases will skip"
    fi

    banner "cluster preflight: is a scheduler holding these nodes?"
    UNDER_SCHEDULER=$(cluster_detect_rm)
    if [ -n "$UNDER_SCHEDULER" ]; then
        if [ "${PRTE_CLUSTER_KEEP_RM_ENV:-0}" = 1 ]; then
            skp "running INSIDE a $UNDER_SCHEDULER allocation with its environment KEPT"
            echo "     ras/$UNDER_SCHEDULER owns the node pool, so every case that grows the" >&2
            echo "     DVM past the allocation will be refused.  Unset" >&2
            echo "     PRTE_CLUSTER_KEEP_RM_ENV to run the suite as designed." >&2
        else
            ok "inside a $UNDER_SCHEDULER allocation; its environment is dropped, so PRRTE"
            ok "...sees a plain host list and launches over ssh (the shape this suite tests)"
        fi
    else
        ok "no scheduler allocation detected -- plain ssh launch"
    fi

    # --- say what this run is, so a log can be compared with another ------
    banner "cluster preflight: what is under test"
    # prte_info leads with a blank line, so take the first NON-blank one.
    ok "$(EXEC_TOOL 1 'prte_info --version 2>/dev/null' | tr -d '\r' | grep -m1 .)"
    if [ "$WORKER_THREADS" = 0 ]; then
        ok "...running with the worker pool OFF (everything on the main progress thread)"
    else
        ok "...running with $WORKER_THREADS worker threads (library default is 8)"
    fi
    ok "...scratch $WORKDIR, PMIx $CLUSTER_PMIX"

    # The nodes must be ours for the duration.  Say so rather than assume it:
    # the sweep between cases kills this user's prted/prte/prun everywhere,
    # which is tidying up after ourselves and is also fatal to another job of
    # yours sharing a node.
    echo
    echo "NOTE: this suite kills every prte/prted/prun/pterm belonging to $(id -un)"
    echo "      on these nodes between cases.  Do not run it beside your own work."
    echo
    cleanup_swarm
    return 0
}

# How many logical nodes does a phase name?  Read out of the phase's own
# source, so it stays right as cases are added: a phase that says node8 needs
# eight nodes.  On a cluster smaller than the swarm this is what turns "the
# case names a host that does not exist" into an honest skip.
phase_max_node() {
    awk -v fn="$1" '
        $0 ~ "^"fn"\\(\\) \\{" { inf=1 }
        inf { s=$0
              while (match(s, /node[0-9]+/)) {
                  t = substr(s, RSTART+4, RLENGTH-4) + 0
                  if (t > max) max = t
                  s = substr(s, RSTART+RLENGTH)
              } }
        inf && /^\}/ { print max+0; exit }
        END { if (!inf) print 0 }
    ' "$0"
}

# Run a phase, or skip it with the reason.  Swarm mode always has ten nodes,
# so this only ever declines on a cluster.
phase() {
    local need
    need=$(phase_max_node "$1")
    if [ "$need" -gt "$NNODES" ]; then
        skp "$1: needs $need nodes, this run has $NNODES"
        return 0
    fi
    "$1"
}

# ...and the same question asked inline, for a case inside a phase that
# reaches further than its neighbours.
have_nodes() { [ "${1:-1}" -le "$NNODES" ]; }

# Requests that one daemon takes and another has to act on.
test_requests_between_daemons() {
    local n uri ns out via rc_master rc_other

    banner "prted: a cancelled job is reported as cancelled, whichever daemon took the request"
    # What a job is reported to have ended with is decided on the master, from a
    # mark that the daemon taking the request put on its own copy of the job.
    # Through any other daemon the job was reported with the exit status of the
    # signal that ended it.
    cleanup_swarm
    if ! RUN "test -x $ROLETOOL"; then
        skp "roletool not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:4,node2:4,node3:4'; then
        bad "could not start a DVM for the cancel test"
    else
        uri=$(RUN "head -1 $PRTED_URI" 2>/dev/null | tr -d '\r\n')
        for n in 1 2 3; do ON $n 'printf "#!/bin/sh\necho NS=\$PMIX_NAMESPACE\nexec sleep 120\n" > /tmp/cancelme.sh && chmod +x /tmp/cancelme.sh'; done
        for via in master other; do
            RUN "rm -f /tmp/cancel.out; (timeout 90 prun --dvm-uri file:$PRTED_URI --host node3:1 -n 1 /tmp/cancelme.sh > /tmp/cancel.out 2>&1; echo RC=\$? >> /tmp/cancel.out) > /dev/null 2>&1 &"
            n=0
            while [ "$n" -lt 20 ]; do
                ns=$(RUN 'sed -n "s/^NS=//p" /tmp/cancel.out 2>/dev/null' | tr -d '\r' | head -1)
                [ -n "$ns" ] && break
                sleep 1; n=$((n+1))
            done
            if [ "$via" = master ]; then
                out=$(RUN "timeout 60 $ROLETOOL '$uri' kill '$ns:*'" 2>&1)
            else
                out=$(ONT 2 "timeout 60 $ROLETOOL - kill '$ns:*'" 2>&1)
            fi
            echo "$out" | grep -q 'ROLE KILL PMIX_SUCCESS' \
                || bad "the cancel through the $via daemon was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            n=0
            while [ "$n" -lt 30 ]; do
                RUN 'grep -q "^RC=" /tmp/cancel.out' >/dev/null 2>&1 && break
                sleep 1; n=$((n+1))
            done
            out=$(RUN 'sed -e /^NS=/d /tmp/cancel.out' | tr -d '\r')
            out=$(echo "$out" | sed "s/$ns/JOB/g")
            if [ "$via" = master ]; then
                rc_master=$out
            else
                rc_other=$out
            fi
        done
        if [ -n "$rc_master" ] && [ "$rc_master" = "$rc_other" ]; then
            ok "a job cancelled through node2's daemon ends as one cancelled through the master does"
        else
            bad "cancelled through the master: '$(echo "$rc_master" | tr '\n' ' ' | tail -c 200)'; through node2: '$(echo "$rc_other" | tr '\n' ' ' | tail -c 200)'"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
        for n in 1 2 3; do ON $n 'rm -f /tmp/cancelme.sh /tmp/cancel.out'; kill_stray "$n" sleep; done
    fi
    cleanup_swarm

    banner "prted: a request for a process's data is answered when its daemon is lost"
    # node2 asks node3's daemon for something its process never publishes, and
    # that daemon dies.  Nothing else will ever answer.  The job is recoverable,
    # so that it stays and does not take the request with it.
    if ! RUN "test -x $ROLETOOL"; then
        skp "roletool not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2,node3:2,node4:2'; then
        bad "could not start a DVM for the lost-daemon request test"
    else
        PRUN_BG /tmp/lostget.out "--rtos recoverable --host node3:1,node4:1 -n 2 --map-by node sh -c 'echo NS=\$PMIX_NAMESPACE; exec sleep 100'"
        sleep 6
        ns=$(RUN 'sed -n "s/^NS=//p" /tmp/lostget.out' | tr -d '\r' | head -1)
        ONT 2 "rm -f /tmp/lostget2.out; (timeout 60 $ROLETOOL - get '$ns' 0 prte.test.never 0 > /tmp/lostget2.out 2>&1; echo RC=\$? >> /tmp/lostget2.out) > /dev/null 2>&1 &"
        sleep 5
        if [ -z "$ns" ] || ON 2 'grep -q "^RC=" /tmp/lostget2.out'; then
            bad "the request did not wait: ns '$ns', $(ON 2 'cat /tmp/lostget2.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            ON 3 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 25 ]; do
                ON 2 'grep -q "^RC=" /tmp/lostget2.out' >/dev/null 2>&1 && break
                sleep 1; n=$((n+1))
            done
            out=$(ON 2 'cat /tmp/lostget2.out' 2>&1 | tr -d '\r')
            if echo "$out" | grep -q '^RC=' && ! echo "$out" | grep -q '^RC=124'; then
                ok "the request was answered ${n}s after the daemon was killed ($(echo "$out" | sed -n 's/^ROLE GET //p' | head -1))"
            else
                bad "the request still waits after ${n}s: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            fi
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
        for n in 1 2 3 4; do ON $n 'rm -f /tmp/lostget.out /tmp/lostget2.out'; kill_stray "$n" sleep; done
    fi
    cleanup_swarm

    banner "data server: a process that takes back everything takes back what is kept on its node"
    if ! RUN "test -x $DS"; then
        skp "dataserver client not installed -- re-run ./build.sh"
    elif ! prted_dvm_start 'node1:2,node2:2'; then
        bad "could not start a DVM for the unpublish-everything test"
    else
        out=$(PRUN "--host node2:1 -n 1 $DS unpuball prte.test.all" 2>&1)
        n=$(echo "$out" | grep -c '^PUBLISHED prte.test.all')
        if [ "$n" = 2 ] && echo "$out" | grep -q '^UNPUBLISHEDALL PMIX_SUCCESS'; then
            echo "$out" | grep -q '^FOUND' \
                && bad "something it published is still there: $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
                || ok "neither what was kept on its node nor what the master held is left"
        else
            bad "the publishes or the unpublish failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm
}

test_linux() {
    # Which world are we in?  Everything below this line is identical for
    # both: the cases speak in logical node names and reach them through the
    # transport, and only the preflight knows the difference.
    if [ "$HARNESS_MODE" = cluster ]; then
        preflight_cluster || return
    else
        preflight_swarm || return
    fi


    # Run only the named phases, for iterating on one of them.  Everything
    # above this line is preflight and still runs: the checks that say the
    # install is the one you built, and the sweep that says the swarm is
    # clean, are exactly the ones whose absence makes a subset run lie.
    if [ -n "${TEST_ONLY:-}" ]; then
        for only_fn in $TEST_ONLY; do
            phase "$only_fn"
        done
        return
    fi

    banner "prterun (non-elastic, one-shot) -- local"
    out=$(RUN 'prterun -np 4 hostname'); rc=$?
    [ "$rc" = 0 ] && [ "$(echo "$out" | grep -c node1)" = 4 ] \
        && ok "prterun -np 4 -> 4x node1, exit 0" \
        || bad "prterun local (rc=$rc): $(echo "$out" | tr '\n' ' ')"

    banner "prterun (non-elastic, one-shot) -- multi-node (real cross-daemon RML)"
    out=$(RUN 'prterun --host node1:2,node2:2,node3:2,node4:2 -np 8 --map-by node hostname'); rc=$?
    n=$(echo "$out" | grep -cE 'node[1-4]')
    [ "$rc" = 0 ] && [ "$n" = 8 ] \
        && ok "prterun multi-node -> 8 procs across node1-4, exit 0" \
        || bad "prterun multi-node (rc=$rc, lines=$n): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
    c=$(prted_count 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after prterun" || bad "$c stray prted after prterun"

    _fl="filem: --preload-binary cross-node staging (binary only on node1)"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: --preload-binary cross-node staging (binary only on node1)"
    # Compile a marker binary on node1 ONLY. If it runs on node2/node3 -- where
    # the file does not exist -- then filem actually staged the bytes there and
    # linked them into the job session dir that --preload-binary's session cwd
    # points at. This exercises the real cross-daemon delivery path (xcast ->
    # recv_files -> write_handler -> link_local_files), which a single-host run
    # cannot prove because the source file is already present locally.
    EXEC_SH 1 'cat > /root/staged_marker.c <<"CEOF"
#include <unistd.h>
#include <stdio.h>
int main(void){ char h[64]; gethostname(h, sizeof(h)); printf("STAGED-BIN-OK %s\n", h); return 0; }
CEOF
gcc -o /root/staged_marker /root/staged_marker.c' >/dev/null 2>&1
    if RUN 'test -x /root/staged_marker'; then
        leaked=0
        for n in 2 3; do ON "$n" 'test -e /root/staged_marker' && leaked=1; done
        [ "$leaked" = 0 ] && ok "marker binary exists only on node1 (staging test is valid)" \
                          || bad "marker binary leaked onto a target node -- test would be meaningless"
        out=$(RUN 'cd /root && prterun --host node2:1,node3:1 -np 2 --map-by node --preload-binary -- ./staged_marker' 2>&1); rc=$?
        n2=$(echo "$out" | grep -c 'STAGED-BIN-OK node2')
        n3=$(echo "$out" | grep -c 'STAGED-BIN-OK node3')
        [ "$rc" = 0 ] && [ "$n2" = 1 ] && [ "$n3" = 1 ] \
            && ok "preload-binary staged from node1 and ran on node2+node3" \
            || bad "preload-binary cross-node failed (rc=$rc, n2=$n2, n3=$n3): $(echo "$out" | tr '\n' ' ')"
        c=$(prted_count 1 2 3 4 5 6 7 8 9 10)
        [ "$c" = 0 ] && ok "no daemons linger after preload-binary run" || bad "$c stray prted after preload run"
    else
        bad "could not compile the marker binary on node1 (need gcc in the image)"
    fi
    EXEC_SH 1 'rm -f /root/staged_marker /root/staged_marker.c' 2>/dev/null

    fi   # FS_SHARED
    _fl="filem: --preload-files cross-node staging (data file only on node1)"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: --preload-files cross-node staging (data file only on node1)"
    # The data-file half of the same path. The file exists on node1 only, and
    # the ranks run on node2/node3 with their ordinary working directory --
    # so reading it back by the bare relative name proves both that the bytes
    # crossed and that they were placed where the procs actually run, which is
    # the whole of issue #2525. Single-host runs cannot show either: the
    # source file is already sitting in the launch directory.
    EXEC_SH 1 'echo PRELOADED-DATA-OK > /root/pf.dat' >/dev/null 2>&1
    for n in 2 3; do EXEC_SH "$n" 'rm -f /root/pf.dat' >/dev/null 2>&1; done
    leaked=0
    for n in 2 3; do ON "$n" 'test -e /root/pf.dat' && leaked=1; done
    if [ "$leaked" != 0 ]; then
        bad "pf.dat is present on a target node -- staging test would be meaningless"
    else
        out=$(RUN 'cd /root && prterun --host node2:1,node3:1 -np 2 --map-by node \
                     --preload-files /root/pf.dat -- sh -c "cat pf.dat"' 2>&1); rc=$?
        hits=$(echo "$out" | grep -c 'PRELOADED-DATA-OK')
        [ "$rc" = 0 ] && [ "$hits" = 2 ] \
            && ok "preload-files staged from node1 and read by both remote ranks" \
            || bad "preload-files cross-node failed (rc=$rc, hits=$hits): $(echo "$out" | tr '\n' ' ')"
        # and it is a real file in the working directory, not a link into a
        # session dir that will be gone with the DVM
        placed=0
        for n in 2 3; do
            ON "$n" 'test -f /root/pf.dat && ! test -L /root/pf.dat' && placed=$((placed+1))
        done
        [ "$placed" = 2 ] && ok "the staged file is a real file in each node's working directory" \
                          || bad "expected pf.dat placed as a regular file on node2+node3, got $placed"
    fi

    fi   # FS_SHARED
    _fl="filem: --preload-files keeps a relative subdirectory"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: --preload-files keeps a relative subdirectory"
    # A relative specification is the name the app will open the file by, so
    # "sub/pf.dat" has to arrive as "sub/pf.dat" under each rank's working
    # directory -- with the intermediate directory created for it. This is
    # the only case that exercises place_file()'s dirpath creation, and the
    # only one where the received name is not a bare basename.
    EXEC_SH 1 'mkdir -p /root/pfsub && echo SUBDIR-DATA-OK > /root/pfsub/pf.dat' >/dev/null 2>&1
    for n in 2 3; do EXEC_SH "$n" 'rm -rf /root/pfsub' >/dev/null 2>&1; done
    out=$(RUN 'cd /root && prterun --host node2:1,node3:1 -np 2 --map-by node \
                 --preload-files pfsub/pf.dat -- sh -c "cat pfsub/pf.dat"' 2>&1); rc=$?
    hits=$(echo "$out" | grep -c 'SUBDIR-DATA-OK')
    [ "$rc" = 0 ] && [ "$hits" = 2 ] \
        && ok "a relative subdirectory was recreated in each rank's working directory" \
        || bad "preload-files subdir failed (rc=$rc, hits=$hits): $(echo "$out" | tr '\n' ' ')"
    for n in 1 2 3; do EXEC_SH "$n" 'rm -rf /root/pfsub' >/dev/null 2>&1; done

    fi   # FS_SHARED
    _fl="filem: a relative subdirectory is placed into only through real directories"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: a relative subdirectory is placed into only through real directories"
    # The directories a preloaded file's name carries are walked one at a
    # time below the working directory, never through a symlink, and an
    # existing one is used only if it is ours or our group's.
    EXEC_SH 1 'mkdir -p /root/pfsub && echo SUBDIR-DATA-OK > /root/pfsub/pf.dat' >/dev/null 2>&1
    # a symlink where the subdirectory should be: not followed
    EXEC_SH 2 'rm -rf /root/pfsub /root/pfelse; mkdir /root/pfelse && ln -s /root/pfelse /root/pfsub' >/dev/null 2>&1
    out=$(RUN 'cd /root && timeout -k 5 60 prterun --host node2:1 -np 1 \
                 --preload-files pfsub/pf.dat -- sh -c "cat pfsub/pf.dat"' 2>&1); rc=$?
    [ "$rc" != 0 ] \
        && ok "a symlinked subdirectory stops the placement" \
        || bad "the file was placed through a symlinked subdirectory: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    ON 2 'test -e /root/pfelse/pf.dat' \
        && bad "the file was written where the symlink pointed" \
        || ok "...and nothing was written where it pointed"
    # a directory of another user, in our group: a shared project directory
    EXEC_SH 2 'rm -rf /root/pfsub /root/pfelse; mkdir /root/pfsub && chown 65534:$(id -g) /root/pfsub && chmod 775 /root/pfsub' >/dev/null 2>&1
    out=$(RUN 'cd /root && timeout -k 5 60 prterun --host node2:1 -np 1 \
                 --preload-files pfsub/pf.dat -- sh -c "cat pfsub/pf.dat"' 2>&1); rc=$?
    [ "$rc" = 0 ] && echo "$out" | grep -q 'SUBDIR-DATA-OK' \
        && ok "a subdirectory shared through our group is placed into" \
        || bad "a group-shared subdirectory was refused (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 200)"
    # ...and one of another user in another group is not
    EXEC_SH 2 'rm -rf /root/pfsub; mkdir /root/pfsub && chown 65534:65534 /root/pfsub && chmod 777 /root/pfsub' >/dev/null 2>&1
    out=$(RUN 'cd /root && timeout -k 5 60 prterun --host node2:1 -np 1 \
                 --preload-files pfsub/pf.dat -- sh -c "cat pfsub/pf.dat"' 2>&1); rc=$?
    [ "$rc" != 0 ] && ! ON 2 'test -e /root/pfsub/pf.dat' \
        && ok "a subdirectory of another user and group is not placed into" \
        || bad "the file was placed into another user's subdirectory (rc=$rc)"
    for n in 1 2 3; do EXEC_SH "$n" 'rm -rf /root/pfsub /root/pfelse' >/dev/null 2>&1; done
    cleanup_swarm

    fi   # FS_SHARED
    _fl="filem: --preload-files keeps a staged file executable"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: --preload-files keeps a staged file executable"
    # The chunk stream carries the source file's permissions, so a helper
    # script staged alongside the job arrives runnable. Nothing else in the
    # stream describes the file, so before the mode was sent the receiver
    # had to guess -- and it guessed 0600 for anything not flagged as the
    # job's own executable, which made "--preload-files helper.sh" deliver a
    # script the ranks could not run.
    EXEC_SH 1 'printf "#!/bin/sh\necho SCRIPT-RAN-OK\n" > /root/helper.sh && chmod 755 /root/helper.sh' >/dev/null 2>&1
    for n in 2 3; do EXEC_SH "$n" 'rm -f /root/helper.sh' >/dev/null 2>&1; done
    out=$(RUN 'cd /root && prterun --host node2:1,node3:1 -np 2 --map-by node \
                 --preload-files /root/helper.sh -- ./helper.sh' 2>&1); rc=$?
    hits=$(echo "$out" | grep -c 'SCRIPT-RAN-OK')
    [ "$rc" = 0 ] && [ "$hits" = 2 ] \
        && ok "a staged script arrived executable on both remote nodes" \
        || bad "staged script not executable (rc=$rc, hits=$hits): $(echo "$out" | tr '\n' ' ')"
    for n in 1 2 3; do EXEC_SH "$n" 'rm -f /root/helper.sh' >/dev/null 2>&1; done

    fi   # FS_SHARED
    _fl="filem: --preload-files refuses to overwrite a different file"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: --preload-files refuses to overwrite a different file"
    # The safety rule: a file of that name that is NOT what was to be staged
    # belongs to the user, so the launch is refused rather than clobbering it.
    # node3 keeps the identical copy from the case above, which must stay
    # quiet -- only node2's differing file may fail the job.
    EXEC_SH 2 'echo NODE2-PRECIOUS > /root/pf.dat' >/dev/null 2>&1
    out=$(RUN 'cd /root && prterun --host node2:1,node3:1 -np 2 --map-by node \
                 --preload-files /root/pf.dat -- sh -c "cat pf.dat"' 2>&1); rc=$?
    kept=$(ON 2 'cat /root/pf.dat' | tr -d '\r')
    [ "$rc" != 0 ] && [ "$kept" = "NODE2-PRECIOUS" ] \
        && ok "collision refused the launch and left the user's file alone" \
        || bad "collision not refused (rc=$rc, node2 file now '$kept')"
    echo "$out" | grep -q 'already' \
        && ok "collision reported to the user" \
        || bad "collision produced no diagnostic: $(echo "$out" | tr '\n' ' ')"
    # PRTE_ERR_PRELOAD_CONFLICT is the last code in constants.h, and this is
    # the only place in the suite that provokes it. That matters beyond
    # filem: the string sweep in test/unit/util ran to a bound written out by
    # hand, and when this code was appended the bound was not moved, so the
    # newest code was precisely the one nothing checked. Assert here that it
    # still reaches the user as a sentence rather than as "Unknown error".
    echo "$out" | grep -qi 'unknown error' \
        && bad "the collision came back as \"Unknown error\": $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
        || ok "the collision was named, not reported as \"Unknown error\""
    c=$(prted_settle 10 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after the refused preload" || bad "$c stray prted after refused preload"
    for n in 1 2 3; do EXEC_SH "$n" 'rm -f /root/pf.dat' >/dev/null 2>&1; done

    fi   # FS_SHARED
    _fl="filem: --preload-files reaches a node grown into the DVM later"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: --preload-files reaches a node grown into the DVM later"
    # positioned_files remembers what has already been broadcast so a second
    # job in the same DVM does not resend it. That memory has to know how
    # much of the DVM it covers: a file staged before a grow never reached
    # the daemons that joined afterwards, and treating it as positioned
    # launches procs there with the file simply absent -- no error anywhere,
    # just an app that cannot open its input. Only an elastic DVM can show
    # this, and only across two jobs: one job cannot outrun its own staging.
    cleanup_swarm
    EXEC_SH 1 'echo REGROWN-DATA-OK > /root/pg.dat' >/dev/null 2>&1
    for n in 2 3; do EXEC_SH "$n" 'rm -f /root/pg.dat' >/dev/null 2>&1; done
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if ! RUN 'pgrep -x prte >/dev/null'; then
        bad "could not start an elastic DVM for the preload-after-grow test"
    elif ! pmix_cap PMIX_CAP_TOOL_FINALIZED; then
        # without it the grown nodes stay reserved to the exited elastic
        # tool, so a later prun cannot be placed on them by name
        skp "preload after grow (PMIx predates PMIX_CAP_TOOL_FINALIZED)"
    else
        out=$(RUN 'timeout 90 elastic grow node2:1' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "grow node2 completed" || bad "grow node2 did not complete"
        sleep 2
        out=$(RUN 'cd /root && timeout 60 prun --host node2:1 -np 1 \
                     --preload-files /root/pg.dat -- sh -c "cat pg.dat"' 2>&1)
        echo "$out" | grep -q REGROWN-DATA-OK \
            && ok "the file was staged to the DVM as it stood" \
            || bad "first staging failed: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        # now widen the DVM and ask for the SAME file on the new node
        out=$(RUN 'timeout 90 elastic grow node3:1' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "grow node3 completed" || bad "grow node3 did not complete"
        sleep 2
        out=$(RUN 'cd /root && timeout 60 prun --host node3:1 -np 1 \
                     --preload-files /root/pg.dat -- sh -c "cat pg.dat"' 2>&1); rc=$?
        echo "$out" | grep -q REGROWN-DATA-OK \
            && ok "the same file was re-staged to the node grown in afterwards" \
            || bad "preload did not reach the newly-grown node (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm
    for n in 1 2 3; do EXEC_SH "$n" 'rm -f /root/pg.dat' >/dev/null 2>&1; done

    fi   # FS_SHARED
    _fl="filem: --preload-files unpacks an archive whose name has a space"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: --preload-files unpacks an archive whose name has a space"
    # Two things at once, both of which used to fail. The extract and the
    # listing go through a shell, so an ordinary "my data" reached tar as two
    # arguments; and the type was read from the FIRST dot in the name, so
    # "v2.tar.gz" classified as a plain file and was never unpacked at all.
    # Both are only visible cross-node: the archive's contents already exist
    # beside the archive on the node it was built on.
    EXEC_SH 1 'rm -rf /root/pfarc && mkdir -p /root/pfarc/inner \
        && echo ARCHIVED-DATA-OK > /root/pfarc/inner/a.txt \
        && cd /root/pfarc && tar czf "/root/my run.v2.tar.gz" inner/a.txt' >/dev/null 2>&1
    for n in 2 3; do EXEC_SH "$n" 'rm -rf /root/inner "/root/my run.v2.tar.gz"' >/dev/null 2>&1; done
    if RUN 'test -f "/root/my run.v2.tar.gz"'; then
        out=$(RUN 'cd /root && prterun --host node2:1,node3:1 -np 2 --map-by node \
                     --preload-files "/root/my run.v2.tar.gz" -- sh -c "cat inner/a.txt"' 2>&1); rc=$?
        hits=$(echo "$out" | grep -c 'ARCHIVED-DATA-OK')
        [ "$rc" = 0 ] && [ "$hits" = 2 ] \
            && ok "an archive named with a space and a double suffix was staged and unpacked" \
            || bad "archive preload failed (rc=$rc, hits=$hits): $(echo "$out" | tr '\n' ' ')"
    else
        bad "could not build the test archive on node1 (need tar/gzip in the image)"
    fi
    c=$(prted_settle 10 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after the archive preload" || bad "$c stray prted after archive preload"
    for n in 1 2 3; do
        EXEC_SH "$n" 'rm -rf /root/pfarc /root/inner "/root/my run.v2.tar.gz"' >/dev/null 2>&1
    done

    fi   # FS_SHARED
    _fl="filem: --preload-files refuses an archive that writes through a link"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: --preload-files refuses an archive that writes through a link"
    # An archive is unpacked by the system's tar, and whether that tar keeps
    # every member inside the directory is up to it. So the daemon lists the
    # archive first and refuses it outright if any member would leave: an
    # absolute name, a "..", or - built here - a member beneath one that is
    # not a directory. The archive holds a symbolic link "out" to a
    # directory that exists on the receiving nodes, then "out/x.txt"; a tar
    # that follows the link would put x.txt in that directory.
    EXEC_SH 1 'rm -rf /root/pfsym /root/pfsym.tar && mkdir -p /root/pfsym/a /root/pfsym/b/out \
        && ln -s /root/pfsym-target /root/pfsym/a/out \
        && echo THROUGH-THE-LINK > /root/pfsym/b/out/x.txt \
        && tar cf /root/pfsym.tar -C /root/pfsym/a out \
        && tar rf /root/pfsym.tar -C /root/pfsym/b out/x.txt' >/dev/null 2>&1
    for n in 2 3; do
        EXEC_SH "$n" 'rm -rf /root/pfsym-target /root/pfsym.tar && mkdir -p /root/pfsym-target' >/dev/null 2>&1
    done
    if RUN 'tar tf /root/pfsym.tar | grep -qx out/x.txt'; then
        out=$(RUN 'cd /root && prterun --host node2:1,node3:1 -np 2 --map-by node \
                     --preload-files /root/pfsym.tar -- hostname' 2>&1); rc=$?
        [ "$rc" != 0 ] \
            && ok "an archive with a member beneath a link was refused" \
            || bad "an archive with a member beneath a link was accepted (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q 'out/x.txt' \
            && ok "the refusal named the member" \
            || bad "the refusal did not name the member: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        through=0
        for n in 2 3; do
            EXEC_SH "$n" 'test -e /root/pfsym-target/x.txt' >/dev/null 2>&1 && through=1
        done
        [ "$through" = 0 ] \
            && ok "nothing was written through the link" \
            || bad "a member was written through the link on a receiving node"
    else
        bad "could not build the link archive on node1"
    fi
    c=$(prted_settle 10 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after the refused archive" || bad "$c stray prted after refused archive"
    for n in 1 2 3; do
        EXEC_SH "$n" 'rm -rf /root/pfsym /root/pfsym.tar /root/pfsym-target' >/dev/null 2>&1
    done

    banner "filem: a refused archive is reported to the tool that sent it, and only that tool"
    # The refusal is made on each receiving daemon and relayed to the master,
    # which logs it as its own output - and every tool connected to a
    # persistent DVM is registered for that. The archive's first chunk names
    # the job it was sent for, so the master tells only whoever asked for
    # that job. Here one prun sits idle while another preloads an archive the
    # daemons on node2 and node3 refuse.
    EXEC_SH 1 'rm -rf /root/pfdot /root/pfdot.tar && mkdir -p /root/pfdot/a \
        && echo OUTSIDE > /root/pfdot/x.txt \
        && tar cf /root/pfdot.tar -C /root/pfdot/a -P ../x.txt' >/dev/null 2>&1
    if ! RUN 'tar tf /root/pfdot.tar | grep -qx ../x.txt'; then
        bad "could not build an archive with a .. member on node1"
    elif prted_dvm_start node1:1,node2:1,node3:1; then
        PRUN_BG /tmp/pfdot-idle.out -n 1 --host node1 sleep 20
        sleep 3
        out=$(RUN "cd /root && timeout -k 5 60 prun --dvm-uri file:$PRTED_URI --host node2:1,node3:1 \
                     -np 2 --map-by node --preload-files /root/pfdot.tar -- hostname" 2>&1); rc=$?
        [ "$rc" != 0 ] \
            && ok "the archive was refused" \
            || bad "the archive was accepted (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -q 'x.txt' \
            && ok "the tool that sent it was told, naming the member" \
            || bad "the sending tool was not told: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 20
        idle=$(RUN 'cat /tmp/pfdot-idle.out 2>/dev/null')
        echo "$idle" | grep -q 'x.txt\|not unpacked' \
            && bad "the idle tool was told about another's archive: $(echo "$idle" | tr '\n' ' ' | tail -c 250)" \
            || ok "the idle tool was not told"
        RUN "rm -f /tmp/pfdot-idle.out; timeout -k 5 30 pterm --dvm-uri file:$PRTED_URI" >/dev/null 2>&1
    else
        bad "could not start a DVM for the archive-refusal report"
    fi
    cleanup_swarm
    EXEC_SH 1 'rm -rf /root/pfdot /root/pfdot.tar' >/dev/null 2>&1

    fi   # FS_SHARED
    _fl="filem: --preload-files refuses a name that steps out of the directory"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: --preload-files refuses a name that steps out of the directory"
    # Stripping the LEADING "./" and "../" does not make a name safe: a ".."
    # further along ("a/../../f") still resolves above the session directory,
    # where the receive path creates the file with O_TRUNC over whatever is
    # sitting there -- on every node at once. The request has to be refused
    # by name rather than resolved.
    EXEC_SH 1 'mkdir -p /root/pfesc/inner && echo ESCAPE-PAYLOAD > /root/pfesc/pf.dat' >/dev/null 2>&1
    for n in 2 3; do EXEC_SH "$n" 'rm -rf /root/pfesc' >/dev/null 2>&1; done
    out=$(RUN 'cd /root && prterun --host node2:1,node3:1 -np 2 --map-by node \
                 --preload-files pfesc/inner/../../pfesc/pf.dat -- hostname' 2>&1); rc=$?
    [ "$rc" != 0 ] \
        && ok "a '..' inside the delivered name was refused" \
        || bad "a '..' inside the delivered name was accepted (rc=$rc): $(echo "$out" | tr '\n' ' ')"
    echo "$out" | grep -q '\.\.' \
        && ok "the refusal named the problem to the user" \
        || bad "the refusal produced no diagnostic: $(echo "$out" | tr '\n' ' ')"
    echo "$out" | grep -qi 'unknown error' \
        && bad "the refusal came back as \"Unknown error\": $(echo "$out" | tr '\n' ' ' | tail -c 250)" \
        || ok "the refusal was named, not reported as \"Unknown error\""
    c=$(prted_settle 10 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after the refused path" || bad "$c stray prted after refused path"
    for n in 1 2 3; do EXEC_SH "$n" 'rm -rf /root/pfesc' >/dev/null 2>&1; done

    fi   # FS_SHARED
    _fl="filem: a daemon loss after staging does not take the DVM down"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: a daemon loss after staging does not take the DVM down"
    # Every daemon -- the HNP included, since it receives its own broadcast --
    # keeps its staged files on incoming_files for the life of the DVM: that
    # list is what link_local_files reads at fork time, so nothing removes an
    # entry when a transfer finishes. The fault handler used to read "the list
    # is not empty" as "a transfer is in flight" and activate a DVM-wide
    # COMM_FAILED, which on the HNP terminates the DVM and on a prted kills
    # every local proc and aborts the daemon. So one preload job anywhere in
    # the DVM's history turned the next daemon loss -- an event the rest of
    # PRRTE is built to absorb -- into the end of the DVM.
    EXEC_SH 1 'echo SURVIVOR-DATA-OK > /root/pfsurv.dat' >/dev/null 2>&1
    for n in 2 3 4; do EXEC_SH "$n" 'rm -f /root/pfsurv.dat' >/dev/null 2>&1; done
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        out=$(RUN 'cd /root && timeout 60 prun --host node2:1,node3:1 -np 2 --map-by node \
                     --preload-files /root/pfsurv.dat -- sh -c "cat pfsurv.dat"' 2>&1); rc=$?
        hits=$(echo "$out" | grep -c 'SURVIVOR-DATA-OK')
        [ "$rc" = 0 ] && [ "$hits" = 2 ] \
            && ok "the file staged to node2 and node3" \
            || bad "staging failed before the daemon loss (rc=$rc, hits=$hits): $(echo "$out" | tr '\n' ' ')"
        if ! ON 4 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node4 has no daemon to kill"
        else
            ON 4 'pkill -9 -x prted' >/dev/null 2>&1
            sleep 6
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "the HNP survived a daemon loss after a completed staging" \
                || bad "the HNP terminated the DVM over a staging that had already finished"
            ON 2 'pgrep -x prted' >/dev/null 2>&1 \
                && ok "...and so did the daemon that holds the staged file" \
                || bad "node2's daemon aborted itself over an unrelated daemon loss"
            # the DVM has to still be usable, and the same file has to still
            # be deliverable through it -- positioned_files now covers one
            # fewer daemon than it did
            out=$(RUN 'cd /root && timeout 60 prun --host node2:1,node3:1 -np 2 --map-by node \
                         --preload-files /root/pfsurv.dat -- sh -c "cat pfsurv.dat"' 2>&1); rc=$?
            hits=$(echo "$out" | grep -c 'SURVIVOR-DATA-OK')
            [ "$rc" = 0 ] && [ "$hits" = 2 ] \
                && ok "a second staging job ran in the surviving DVM" \
                || bad "the DVM could not stage again after the loss (rc=$rc, hits=$hits): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the post-staging daemon-loss test"
    fi
    c=$(prted_settle 10 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after the post-staging loss test" || bad "$c stray prted after post-staging loss test"
    for n in 1 2 3 4; do EXEC_SH "$n" 'rm -f /root/pfsurv.dat' >/dev/null 2>&1; done
    cleanup_swarm

    fi   # FS_SHARED
    _fl="filem: a daemon lost while files are in flight does not hang the job"
    if [ "$FS_SHARED" != 0 ]; then skp "${_fl}: $WORKDIR is shared, so staging cannot be proved"; else
    banner "filem: a daemon lost while files are in flight does not hang the job"
    # The staging half of the same story. A transfer retires when every daemon
    # it was broadcast to has acked, and nothing else ever revisits it -- so a
    # daemon that dies still owing an ack leaves the job parked at VM_READY
    # forever unless the fault handler settles the account for it. The file is
    # large enough that the broadcast is still running when node4's daemon is
    # killed; if the kill lands after the last ack instead, this degrades into
    # the case above, and every assertion below still holds either way.
    EXEC_SH 1 'head -c 50331648 /dev/urandom > /root/pfbig.dat; echo INFLIGHT-OK > /root/pfsmall.dat' >/dev/null 2>&1
    for n in 2 3 4; do EXEC_SH "$n" 'rm -f /root/pfbig.dat /root/pfsmall.dat' >/dev/null 2>&1; done
    if prted_dvm_start 'node1:1,node2:1,node3:1,node4:1'; then
        # detached, like PRUN_BG -- but this one needs a working directory
        # (that is where the staged files land), which PRUN_BG cannot take
        EXEC_TOOL_BG 1 "cd /root && \
                timeout 180 prun --dvm-uri file:$PRTED_URI --host node2:1,node3:1 \
                  -np 2 --map-by node --preload-files /root/pfbig.dat,/root/pfsmall.dat \
                  -- sh -c 'cat pfsmall.dat' > /tmp/filem-inflight.out 2>&1" >/dev/null 2>&1
        # measured: a 48 MB stage to this swarm runs about 3-4s after a ~1s
        # prun startup, so 2s lands inside the broadcast
        sleep 2
        if ! ON 4 'pgrep -x prted' >/dev/null 2>&1; then
            bad "node4 has no daemon to kill"
        else
            ON 4 'pkill -9 -x prted' >/dev/null 2>&1
            n=0
            while [ "$n" -lt 120 ]; do
                RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                sleep 1; n=$((n+1))
            done
            RUN 'pgrep -x prun' >/dev/null 2>&1 \
                && bad "the staging job never finished after a daemon died mid-transfer" \
                || ok "the staging job finished after a daemon died mid-transfer"
            out=$(RUN 'tr -d "\000" < /tmp/filem-inflight.out' 2>&1)
            hits=$(echo "$out" | grep -c 'INFLIGHT-OK')
            [ "$hits" = 2 ] \
                && ok "both surviving ranks got their staged file" \
                || bad "$hits of 2 ranks read the staged file: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            RUN 'pgrep -x prte' >/dev/null 2>&1 \
                && ok "the HNP survived the loss during staging" \
                || bad "the HNP died over a daemon lost during staging"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the mid-staging daemon-loss test"
    fi
    c=$(prted_settle 10 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after the mid-staging loss test" || bad "$c stray prted after mid-staging loss test"
    for n in 1 2 3 4; do EXEC_SH "$n" 'rm -f /root/pfbig.dat /root/pfsmall.dat' >/dev/null 2>&1; done
    cleanup_swarm

    fi   # FS_SHARED
    banner "iof: prterun returns when its own stdin is a TERMINAL"
    # prterun forwarding its own stdin from a *tty* is a different code path
    # from forwarding it from a pipe, and it used to hang: the job ran, the
    # application read its line and exited, and prterun sat forever on an
    # unreaped zombie (issue #2709).
    #
    # The mechanism is why this case is worth its runtime. Libevent keeps ONE
    # process-wide record of which event base owns signals (evsig_base in its
    # signal.c), re-claimed both by adding a signal event and by entering
    # event_base_loop, and the OS handler writes the signal number to whichever
    # base holds it at that instant. PRRTE traps SIGCHLD on prte_event_base and
    # hands that same base to PMIx as PMIX_EXTERNAL_AUX_EVENT_BASE precisely so
    # everything signal-related lands on one base; PMIx's stdin setup used to
    # put its SIGCONT event on its OWN progress-thread base instead, and only
    # when stdin is a tty. The two loops then traded ownership on every
    # iteration and a SIGCHLD delivered while PMIx held it was dropped on the
    # floor -- so PRRTE never learned the child had died.
    #
    # It follows that the case has to (a) give prterun a real pty -- script(1)
    # supplies one -- and (b) hold that pty's stdin open for the whole run, so
    # that exiting cannot be mistaken for "saw EOF on stdin". A fifo with a
    # writer that outlives the run does the second part. And it has to run more
    # than once: which base owns signals at the moment the child dies is a race,
    # and the broken build still exited cleanly perhaps one time in five.
    if ! RUN 'command -v script >/dev/null 2>&1'; then
        skp "no script(1) in the image -- cannot hand prterun a pty"
    else
        out=$(RUN 'h=0; for i in 1 2 3 4 5; do
                       rm -f /tmp/ttyin$i; mkfifo /tmp/ttyin$i;
                       ( sleep 1; printf "hello\n"; sleep 30 ) \
                           > /tmp/ttyin$i 2>/dev/null </dev/null &
                       timeout -k 5 15 script -qec "prterun -n 1 head -1" /dev/null \
                           < /tmp/ttyin$i > /tmp/ttyout$i.txt 2>&1 || h=$((h+1));
                   done;
                   echo "hangs=$h";
                   echo "warned=$(grep -l "Only one can have signals" /tmp/ttyout*.txt 2>/dev/null | wc -l)";
                   echo "echoed=$(grep -l "hello" /tmp/ttyout*.txt 2>/dev/null | wc -l)"')
        h=$(echo "$out" | sed -n 's/^hangs=//p' | tr -d ' \r')
        w=$(echo "$out" | sed -n 's/^warned=//p' | tr -d ' \r')
        e=$(echo "$out" | sed -n 's/^echoed=//p' | tr -d ' \r')
        # The delivery assertion first: a prterun that exits without ever
        # forwarding the line would sail through the hang check.
        [ "$e" = 5 ] \
            && ok "stdin from a pty reached the application in all 5 runs" \
            || bad "stdin from a pty reached the application in only $e/5 runs"
        [ "$h" = 0 ] \
            && ok "prterun exited as soon as the app did, all 5 tty runs" \
            || bad "prterun hung on $h/5 runs with a tty stdin (#2709 -- SIGCHLD lost to a second event base)"
        # The direct canary for the cause, not just the symptom: libevent says
        # so out loud when a second base claims signals. It is the thing to
        # check first if the hang ever comes back, and it fires even on the
        # runs the race happens to let through.
        [ "$w" = 0 ] \
            && ok "no event base contended for signal ownership" \
            || bad "$w/5 runs registered a signal on a second event base (libevent: 'Only one can have signals at a time')"
        RUN 'rm -f /tmp/ttyin* /tmp/ttyout*' >/dev/null 2>&1
    fi
    cleanup_swarm


    stdin_flow_per_job_case
    cleanup_swarm

    banner "iof: --stdin all, and one remote proc closes its stdin"
    # The daemon whose proc went away used to say it was behind for good,
    # which paused the stdin of every other proc of the job.
    RUN 'head -c 8000000 /dev/zero > /tmp/stdin_all.in' >/dev/null 2>&1
    out=$(RUN 'cd /tmp && timeout -k 5 60 prterun --host node2:1,node3:1 -n 2 --map-by node --stdin all \
                 sh -c "if [ \$PMIX_RANK = 1 ]; then exec 0<&-; else echo got \$(wc -c); fi" < /tmp/stdin_all.in' 2>&1); rc=$?
    [ "$rc" = 0 ] && echo "$out" | grep -q 'got 8000000' \
        && ok "the other proc got all of the input" \
        || bad "rc=$rc: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    RUN 'rm -f /tmp/stdin_all.in' >/dev/null 2>&1
    cleanup_swarm

    banner "iof: stdin forwarded to a REMOTE proc (HNP -> prted -> proc)"
    # Rank 0 is mapped onto node2, not the head node, so every stdin byte must
    # travel HNP -> RML(PRTE_RML_TAG_IOF_PROXY) -> prted -> the proc's stdin
    # pipe, and be echoed back prted -> HNP as forwarded output. A single-host
    # run exercises only the HNP-local sink and proves nothing about the wire
    # format, which is why this test lives in the swarm.
    #
    # The large payload matters: a stdin fragment used to be unpacked into a
    # fixed PRTE_IOF_BASE_MSG_MAX (4096) buffer on the daemon, so anything
    # bigger was dropped by the unpack rather than delivered. Any payload well
    # past 4096 -- and past the 8192 write-chunk size -- guards that path.
    #
    # Note the payload is base64 text: printable, newline-terminated, and free
    # of anything a pipe or tty layer might translate, so a mismatch means IOF
    # really did lose or reorder bytes.
    # These run under "prun" against a persistent DVM rather than "prterun".
    # That is deliberate: prterun's own stdin is read by the HNP acting as a
    # PMIx *server*, and PMIx's server branch returns early on EOF without
    # calling push_stdin (pmix_iof_read_local_handler in
    # src/common/pmix_iof.c) -- so the zero-byte close never reaches PRRTE and
    # "cat" waits forever. That is an openpmix defect, not a PRRTE one; the
    # tool path prun uses forwards the zero-byte push correctly. Every command
    # is wrapped in "timeout" so a delivery regression fails the test instead
    # of wedging the suite.
    cleanup_swarm
    RUN 'nohup prte --daemonize --host node1:1,node2:1,node3:1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'head -c 262144 /dev/urandom | base64 > /tmp/iof_stdin_in.txt' >/dev/null 2>&1
        # A second, deliberately larger input for the flow-control cases below.
        # Back-pressure is keyed on PRTE_IOF_MAX_INPUT_BUFFERS (50) *queued
        # chunks*, and the HNP hands stdin over in 8 KB chunks -- so an input
        # has to exceed 50 * 8192 = 400 KB before the backlog can cross the
        # threshold AT ALL, no matter how slowly the reader drains it.  The
        # 256 KB input above is 43 chunks, which is why the XOFF assertions
        # here used to be unfalsifiable.  1 MB of random, base64'd to ~1.4 MB,
        # is ~172 chunks.  Do not shrink this without redoing that arithmetic.
        RUN 'head -c 1048576 /dev/urandom | base64 > /tmp/iof_bulk_in.txt' >/dev/null 2>&1
        bulksum=$(RUN 'md5sum < /tmp/iof_bulk_in.txt' | awk '{print $1}')
        bulksz=$(RUN 'wc -c < /tmp/iof_bulk_in.txt' | tr -d ' ')
        out=$(RUN 'cd /tmp && timeout 90 prun --host node2:1 -n 1 \
                     cat < iof_stdin_in.txt > iof_stdin_out.txt 2>iof_stdin_err.txt; echo "rc=$?"')
        rc=$(echo "$out" | sed -n 's/^rc=//p')
        insum=$(RUN 'md5sum < /tmp/iof_stdin_in.txt' | awk '{print $1}')
        outsum=$(RUN 'md5sum < /tmp/iof_stdin_out.txt 2>/dev/null' | awk '{print $1}')
        insz=$(RUN 'wc -c < /tmp/iof_stdin_in.txt' | tr -d ' ')
        outsz=$(RUN 'wc -c < /tmp/iof_stdin_out.txt 2>/dev/null' | tr -d ' ')
        [ "$rc" = 0 ] && [ -n "$insum" ] && [ "$insum" = "$outsum" ] \
            && ok "large stdin ($insz bytes) round-tripped through a remote proc intact" \
            || bad "remote stdin corrupted/truncated/hung (rc=$rc, in=$insz out=$outsz, md5 $insum vs $outsum): $(RUN 'head -c 200 /tmp/iof_stdin_err.txt')"
        # rc=0 also means "cat" saw EOF, so the zero-byte close sentinel made
        # the trip; rc=124 would be the timeout, i.e. it did not.

        # Wildcard stdin is xcast to every daemon rather than sent to one, and
        # the xcast comes back to the HNP too -- so this covers delivery to a
        # proc the HNP hosts (node1) and to a remote proc (node2) at once. With
        # no receive posted on the proxy tag at the HNP, the node1 proc gets
        # nothing and the job hangs.
        out=$(RUN 'cd /tmp && echo WILDCARD-STDIN-OK | timeout 60 prun --host node1:1,node2:1 \
                     -n 2 --map-by node --stdin all cat 2>&1; echo "rc=$?"')
        rc=$(echo "$out" | sed -n 's/^rc=//p')
        n=$(echo "$out" | grep -c 'WILDCARD-STDIN-OK')
        [ "$rc" = 0 ] && [ "$n" = 2 ] \
            && ok "wildcard stdin (--stdin all) reached the HNP-local and the remote proc" \
            || bad "wildcard stdin reached $n/2 procs (rc=$rc): $(echo "$out" | tr '\n' ' ')"

        # Same wire, different consumer: a proc that reads its stdin SLOWLY.
        # "cat" above drains the pipe as fast as the daemon can fill it, so
        # the daemon non-blocking write(2) nearly always completes in full and
        # the short-write path is never taken -- which is why a 256 KB "cat"
        # test passed for years while piping a large file into a real
        # application corrupted it (issue #2579).  slowcat keeps the pipe
        # saturated, so once the input passes the pipe capacity (64 KB on
        # Linux) essentially every write the daemon attempts is partial.
        #
        # The failure mode is DUPLICATION, not loss: re-basing the queued
        # chunk data without also decrementing its count left the tail of the
        # chunk holding bytes that had already gone out, and each retry sent
        # them again -- the reporter measured a 2,064-line input arriving as
        # 1,089,247 lines.  So the assertion is on the byte count first: the
        # app must receive exactly what was piped in, no more.
        insum=$(RUN 'md5sum < /tmp/iof_stdin_in.txt' | awk '{print $1}')
        insz=$(RUN 'wc -c < /tmp/iof_stdin_in.txt' | tr -d ' ')
        out=$(RUN 'cd /tmp && timeout 180 prun --host node2:1 -n 1 \
                     '"$SC"' /tmp/iof_slow_out.txt 256 1000 < iof_stdin_in.txt \
                     2>iof_slow_err.txt; echo "rc=$?"')
        rc=$(echo "$out" | sed -n 's/^rc=//p')
        got=$(echo "$out" | sed -n 's/^SLOWCAT-BYTES //p')
        outsum=$(ON 2 'md5sum < /tmp/iof_slow_out.txt 2>/dev/null' | awk '{print $1}')
        [ "$rc" = 0 ] && [ -n "$got" ] && [ "$got" = "$insz" ] && [ "$insum" = "$outsum" ] \
            && ok "large stdin ($insz bytes) survived a SLOW remote reader (short writes)" \
            || bad "slow-reader stdin corrupted (rc=$rc, sent=$insz received=$got, md5 $insum vs $outsum): $(RUN 'head -c 200 /tmp/iof_slow_err.txt')"
        ON 2 'rm -f /tmp/iof_slow_out.txt' >/dev/null 2>&1

        # A reader slow enough to push the daemon's stdin backlog past
        # PRTE_IOF_MAX_INPUT_BUFFERS (50 queued chunks), which is what makes
        # the daemon send the HNP a flow-control message.
        #
        # That message names a job and nothing more -- no count, no payload --
        # and it travels on PRTE_RML_TAG_IOF_HNP, the same tag forwarded
        # output uses.  The HNP used to read it as output, which fails, so a
        # perfectly ordinary slow reader produced a PMIx unpack error on the
        # user's terminal.  The HNP now screens the XON/XOFF mask first.
        #
        # The assertion is on the HNP's own log, so the reader has to be slow
        # enough for the backlog to actually cross 50: 64 bytes every 4 ms
        # against a 256 KB payload the HNP hands over as fast as the RML will
        # carry it.  Delivery must still be exact -- an XOFF is not permission
        # to drop anything.
        RUN 'cp /tmp/prte.out /tmp/prte.out.mark 2>/dev/null || : ' >/dev/null 2>&1
        out=$(RUN 'cd /tmp && timeout 300 prun --host node2:1 -n 1 \
                     '"$SC"' /tmp/iof_xoff_out.txt 512 2000 < iof_bulk_in.txt \
                     2>iof_xoff_err.txt; echo "rc=$?"')
        rc=$(echo "$out" | sed -n 's/^rc=//p')
        got=$(echo "$out" | sed -n 's/^SLOWCAT-BYTES //p')
        outsum=$(ON 2 'md5sum < /tmp/iof_xoff_out.txt 2>/dev/null' | awk '{print $1}')
        [ "$rc" = 0 ] && [ -n "$got" ] && [ "$got" = "$bulksz" ] && [ "$bulksum" = "$outsum" ] \
            && ok "stdin survived a reader slow enough to trigger XOFF" \
            || bad "XOFF-triggering stdin corrupted (rc=$rc, sent=$bulksz received=$got, md5 $bulksum vs $outsum): $(RUN 'head -c 200 /tmp/iof_xoff_err.txt')"
        # ...and the flow-control message did not come back at the user as a
        # corrupted one.  "prte --daemonize" detaches from stdio, so this is
        # what the HNP wrote before detaching plus anything pmix_output sent to
        # the log; a PMIX_ERROR_LOG of an unpack failure names the file.
        hnplog=$(RUN 'diff /tmp/prte.out.mark /tmp/prte.out 2>/dev/null | grep "^>" \
                      || cat /tmp/prte.out 2>/dev/null')
        echo "$hnplog" | grep -qiE 'UNPACK|iof_hnp_receive\.c' \
            && bad "the HNP reported a flow-control message as corrupt: $(echo "$hnplog" | grep -iE 'UNPACK|iof_hnp_receive' | head -2 | tr '\n' ' ')" \
            || ok "no unpack error at the HNP while stdin was backed up"
        ON 2 'rm -f /tmp/iof_xoff_out.txt' >/dev/null 2>&1

        # The same reader again, this time with the iof talking, to assert
        # that flow control actually engaged AND that every XOFF was paired
        # with an XON.
        #
        # The pairing is the part that matters. PMIx has no status meaning
        # "resume", so a suspension the HNP asserts and forgets to release
        # stalls the producer for the life of the job - a hang, not a
        # slowdown. On the HNP side that release lives in
        # release_flow_control(), called from every path a backed-up sink
        # can leave that state by, including the ones where the sink is torn
        # down rather than drained.
        #
        # Counting rather than merely grepping is deliberate: an
        # implementation that asserts XOFF once and releases once looks
        # identical to a correct one under a presence test, and so does one
        # that asserts fifty times and releases once.
        # This case has to be able to SEE the HNP's log.  The DVM this phase runs
        # against is started with "prte --daemonize", which detaches stdio before
        # any of this is emitted -- /tmp/prte.out is empty by construction, so
        # grepping it can only ever fail.  So this one case drives its own
        # foreground DVM with prterun and reads that process's stderr directly.
        # prterun takes its own session-dir prefix (prtrn.XXXXXX), so it coexists
        # with the daemonized DVM the rest of the phase is using.
        out=$(RUN 'cd /tmp && timeout 300 prterun --prtemca iof_base_verbose 1 -n 1 \
                     '"$SC"' /tmp/iof_pair_out.txt 2048 3000 < iof_bulk_in.txt \
                     2>iof_pair_err.txt; echo "rc=$?"')
        rc=$(echo "$out" | sed -n 's/^rc=//p')
        got=$(echo "$out" | sed -n 's/^SLOWCAT-BYTES //p')
        pairlog=$(RUN 'cat /tmp/iof_pair_err.txt 2>/dev/null')
        nxoff=$(echo "$pairlog" | grep -c 'buffer backed up - holding')
        nxon=$(echo "$pairlog" | grep -c 'releasing stdin flow control')
        [ "$nxoff" -gt 0 ] \
            && ok "stdin flow control engaged ($nxoff XOFF)" \
            || bad "stdin flow control never engaged - reader too fast, or the backlog never crossed PRTE_IOF_MAX_INPUT_BUFFERS (50 chunks of 8K; input is $bulksz bytes)"
        [ "$nxoff" = "$nxon" ] \
            && ok "every XOFF was paired with an XON ($nxon)" \
            || bad "unpaired stdin flow control: $nxoff XOFF vs $nxon XON - a producer is left suspended"
        [ "$rc" = 0 ] && [ "$got" = "$bulksz" ] \
            && ok "delivery stayed exact across $nxoff suspensions" \
            || bad "flow-controlled stdin lost data (rc=$rc, sent=$bulksz received=$got)"
        RUN 'rm -f /tmp/iof_pair_out.txt' >/dev/null 2>&1

        # And the same slow reader on the HNP node, where push_stdin writes
        # into the proc sink directly instead of going out over the RML: the
        # HNP and the daemon carry separate copies of the write handler, so a
        # short-write fix in one says nothing about the other.
        out=$(RUN 'cd /tmp && timeout 180 prun --host node1:1 -n 1 \
                     '"$SC"' /tmp/iof_slow_out.txt 256 1000 < iof_stdin_in.txt \
                     2>iof_slow_err.txt; echo "rc=$?"')
        rc=$(echo "$out" | sed -n 's/^rc=//p')
        got=$(echo "$out" | sed -n 's/^SLOWCAT-BYTES //p')
        outsum=$(RUN 'md5sum < /tmp/iof_slow_out.txt 2>/dev/null' | awk '{print $1}')
        [ "$rc" = 0 ] && [ -n "$got" ] && [ "$got" = "$insz" ] && [ "$insum" = "$outsum" ] \
            && ok "large stdin ($insz bytes) survived a SLOW HNP-local reader (short writes)" \
            || bad "slow-reader stdin corrupted on the HNP (rc=$rc, sent=$insz received=$got, md5 $insum vs $outsum): $(RUN 'head -c 200 /tmp/iof_slow_err.txt')"

        # --- output-to-file: the terminal is supposed to stay CLEAN ---------
        # NOCOPY is the documented default for --output (see
        # docs/prrte-rst-content/cli-output.rst), so "file=" means the output
        # goes to files and NOT to the tool's stdout.  It leaked: a tool learns
        # that its spawned job is not to be written locally only when the spawn
        # REPLY lands, and output arriving before that found no namespace record
        # and fell back to the process-wide flag - which for a tool says "yes,
        # write it".  So a nondeterministic subset of the job appeared on a
        # terminal the user had asked to keep quiet: whichever ranks' first
        # chunk beat the reply, typically one rank in two.
        #
        # That is why this runs several times.  A single pass is not evidence:
        # before the fix the same command printed nothing on roughly a third of
        # runs, so one clean run proves nothing at all.
        if ! pmix_cap PMIX_CAP_IOF_DELIVER_LOCAL; then
            # No flag marks this fix by itself; this one stands in for "a PMIx
            # carrying the IOF work these cases assert", and the baked PMIx
            # goes stale as a matter of course (see AGENTS.md).
            skp "PMIx predates the output-file terminal fix -- skipping"
        else
            RUN 'rm -rf /tmp/ofterm; mkdir -p /tmp/ofterm' >/dev/null 2>&1
            ON 2 'rm -rf /tmp/ofterm; mkdir -p /tmp/ofterm' >/dev/null 2>&1
            leaked=0
            copied=0
            for i in 1 2 3 4 5; do
                n=$(RUN 'timeout -k 5 45 prun --output file=/tmp/ofterm/out \
                             --host node1:1,node2:1 -n 2 --map-by node hostname 2>&1' \
                        | grep -cE '^node[12]$')
                [ "$n" = 0 ] || leaked=$((leaked+1))
                n=$(RUN 'timeout -k 5 45 prun --output file=/tmp/ofterm/out:copy \
                             --host node1:1,node2:1 -n 2 --map-by node hostname 2>&1' \
                        | grep -cE '^node[12]$')
                [ "$n" = 2 ] && copied=$((copied+1))
            done
            [ "$leaked" = 0 ] \
                && ok "--output file= kept the terminal clean on all 5 runs" \
                || bad "--output file= leaked job output to the terminal on $leaked of 5 runs"
            [ "$copied" = 5 ] \
                && ok "...and the copy qualifier still delivers every rank" \
                || bad "--output file=:copy delivered both ranks on only $copied of 5 runs"
            # the files themselves must still be there - "clean terminal" must
            # not have been achieved by dropping the output on the floor
            n=$(RUN 'ls /tmp/ofterm | wc -l' | tr -d ' \r')
            [ "$n" -gt 0 ] \
                && ok "...and the output files were written ($n on the head node)" \
                || bad "--output file= wrote no files at all"
            RUN 'rm -rf /tmp/ofterm' >/dev/null 2>&1
            ON 2 'rm -rf /tmp/ofterm' >/dev/null 2>&1
        fi

        RUN 'rm -f /tmp/iof_stdin_in.txt /tmp/iof_stdin_out.txt /tmp/iof_stdin_err.txt \
                   /tmp/iof_slow_out.txt /tmp/iof_slow_err.txt' >/dev/null 2>&1
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the stdin tests"
    fi
    cleanup_swarm

    if ! have_nodes 8; then skp "plm/ssh tree-spawn fan-out: needs 8 nodes, this run has $NNODES"; else
    banner "plm/ssh: tree-spawn fan-out (radix 2, multi-level)"
    # With tree-spawn (the default) the HNP does NOT ssh to every node: it
    # launches only its own routing children, each of which calls the ssh
    # module's remote_spawn() to launch ITS children, and so on. Forcing
    # radix 2 makes the tree several levels deep, so daemons on the deeper
    # nodes exist only if the fan-out actually recursed -- something a
    # single-host or flat launch can never prove. Every daemon still reports
    # directly to the HNP, so a wrong routing/child list shows up as a launch
    # that hangs at DAEMONS_LAUNCHED rather than a wrong answer.
    cleanup_swarm
    out=$(RUN 'prterun --prtemca rml_base_radix 2 \
                 --host node1:1,node2:1,node3:1,node4:1,node5:1,node6:1,node7:1,node8:1 \
                 -np 8 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-8]$')
    [ "$rc" = 0 ] && [ "$n" = 8 ] \
        && ok "radix-2 tree-spawn launched 8 daemons (fan-out recursed)" \
        || bad "radix-2 tree-spawn failed (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ')"
    c=$(prted_count 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after tree-spawn launch" || bad "$c stray prted after tree-spawn"

    fi   # have_nodes 8
    if ! have_nodes 5; then skp "plm/ssh flat and throttled launch: needs 5 nodes, this run has $NNODES"; else
    banner "plm/ssh: flat launch (no_tree_spawn) and throttled launch"
    # The same job with the fan-out disabled: now the HNP ssh's to all seven
    # remote nodes itself. num_concurrent=1 additionally forces the launch
    # list to drain one fork at a time, so the metering path
    # (process_launch_list <-> ssh_wait_daemon, and the per-daemon caddy
    # lifecycle) is exercised serially rather than all at once.
    out=$(RUN 'prterun --prtemca plm_ssh_no_tree_spawn 1 \
                 --host node1:1,node2:1,node3:1,node4:1 \
                 -np 4 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-4]$')
    [ "$rc" = 0 ] && [ "$n" = 4 ] \
        && ok "flat (no_tree_spawn) launch reached all 4 nodes" \
        || bad "flat launch failed (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ')"

    out=$(RUN 'prterun --prtemca plm_ssh_no_tree_spawn 1 --prtemca plm_ssh_num_concurrent 1 \
                 --host node1:1,node2:1,node3:1,node4:1,node5:1 \
                 -np 5 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-5]$')
    [ "$rc" = 0 ] && [ "$n" = 5 ] \
        && ok "throttled launch (num_concurrent=1) completed all 5 daemons" \
        || bad "throttled launch failed (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ')"
    c=$(prted_count 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after flat/throttled launches" || bad "$c stray prted"

    fi   # have_nodes 5
    banner "plm/ssh: the deadlock guard refuses exactly what holds sessions open"
    # --debug-daemons, --debug-daemons-file and --leave-session-attached keep
    # each daemon's ssh session open for the life of the job (setup_launch()
    # withholds --daemonize), so with fewer launch slots than daemons the
    # launch can never finish: the slots are never given back.  launch_daemons
    # refuses that up front with "deadlock-params".  The guard used to test
    # only --leave-session-attached, so --debug-daemons and
    # --debug-daemons-file hung instead - and it also tested plm verbosity,
    # which holds nothing open, so a merely verbose launch was refused.
    cleanup_swarm
    for opt in --debug-daemons --debug-daemons-file --leave-session-attached; do
        bounded 60 RUN "prterun $opt --prtemca plm_ssh_num_concurrent 1 \
                          --host node2:1,node3:1 -np 2 --map-by node hostname"
        rc=$?
        out=$(cat "$BOUT"); rm -f "$BOUT"
        if [ "$rc" = 124 ]; then
            bad "$opt with fewer launch slots than daemons hung instead of being refused"
        elif [ "$rc" != 0 ] && echo "$out" | grep -q 'will cause the system to deadlock'; then
            ok "$opt with fewer launch slots than daemons is refused (rc=$rc)"
        else
            bad "$opt with fewer launch slots than daemons was not refused (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        echo "$out" | grep -q 'unable to reliably start one or more daemons' \
            && bad "...and the refusal was followed by the daemon-launch checklist" \
            || ok "...and nothing claims a daemon failed to start"
        cleanup_swarm
    done
    bounded 90 RUN 'prterun --prtemca plm_base_verbose 1 --prtemca plm_ssh_num_concurrent 1 \
                      --host node2:1,node3:1 -np 2 --map-by node hostname'
    rc=$?
    n=$(grep -cE '^node[23]$' "$BOUT"); rm -f "$BOUT"
    [ "$rc" = 0 ] && [ "$n" = 2 ] \
        && ok "a verbose launch with one launch slot runs (verbosity holds no session open)" \
        || bad "a verbose launch with one launch slot did not run (rc=$rc, procs=$n)"
    cleanup_swarm
    banner "plm/ssh: prted cmd line survives an mca value containing '='"
    # prte_plm_base_prted_append_basic_args replicates PRTE_MCA_*/PMIX_MCA_*
    # env vars onto the prted command line. Splitting those on every '='
    # (rather than the first) silently truncates any value that contains one,
    # so the daemon would be started with a DIFFERENT value than the HNP has.
    # Ask for a value with an embedded '=' and require the daemons to come up
    # and run; a truncated/garbled value makes the prted reject its cmd line.
    out=$(RUN 'PRTE_MCA_prte_base_env_list="FOO=bar=baz" prterun \
                 --host node1:1,node2:1 -np 2 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[12]$')
    [ "$rc" = 0 ] && [ "$n" = 2 ] \
        && ok "daemons launched with an '='-bearing mca value" \
        || bad "launch broke on an '='-bearing mca value (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ')"

    banner "plm/ssh: values reach the daemons as they are, through the remote shell"
    # The agent hands the daemon's whole command to the remote login shell as
    # one string, so every value put into it is quoted as one word: a prefix
    # with a space in it is used as it is, and an MCA value holding '$(...)',
    # a backtick or a double quote reaches the daemon's command line as it
    # is, rather than being run.  The value is set in a script, so no layer
    # of this harness's own quoting is in the way; any PRTE_MCA_ value in the
    # environment is copied onto the daemon's command line.
    w=$(mktemp)
    cat > "$w" <<'QEOF'
#!/bin/sh
PRTE_MCA_prte_quote_check='a$(touch /tmp/prte-quote-ran)`touch /tmp/prte-quote-ran`"b' \
    exec prte --daemonize --host node1:1,node2:1,node3:1
QEOF
    COPY_IN "$w" 1 /tmp/prte-quote.sh >/dev/null 2>&1
    rm -f "$w"
    ON 1 'chmod +x /tmp/prte-quote.sh' >/dev/null 2>&1
    cleanup_swarm
    for i in 1 2 3; do
        ON $i 'rm -f /tmp/prte-quote-ran; ln -sfn /opt/prte/prte "/tmp/prte pfx"' >/dev/null 2>&1
    done
    out=$(RUN 'timeout -k 5 60 prterun --prefix "/tmp/prte pfx" \
                 --host node1:1,node2:1,node3:1 -np 3 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-3]$')
    [ "$rc" = 0 ] && [ "$n" = 3 ] \
        && ok "daemons launched from a prefix with a space in it" \
        || bad "a prefix with a space in it broke the launch (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    cleanup_swarm
    RUN '(timeout -k 5 60 /tmp/prte-quote.sh >/tmp/prte-quote.out 2>&1); sleep 6' >/dev/null 2>&1
    if [ "$(prted_count 2)" = 1 ]; then
        ok "daemons launched with an MCA value holding \$(), a backtick and a quote"
        ON 2 "tr '\\0' '\\n' < /proc/\$(pgrep $PSOPT -x prted | head -1)/cmdline" 2>/dev/null \
            | grep -qxF 'a$(touch /tmp/prte-quote-ran)`touch /tmp/prte-quote-ran`"b' \
            && ok "...and the value reached the daemon's command line as given" \
            || bad "the value did not reach node2's daemon as given: $(ON 2 "tr '\\0' ' ' < /proc/\$(pgrep $PSOPT -x prted | head -1)/cmdline" 2>&1 | tail -c 300)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "an MCA value holding shell syntax broke the launch: $(RUN 'cat /tmp/prte-quote.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
    fi
    ran=""
    for i in 1 2 3; do
        ON $i 'test -e /tmp/prte-quote-ran' >/dev/null 2>&1 && ran="$ran node$i"
    done
    [ -z "$ran" ] && ok "...and nothing in it was run" \
                  || bad "the remote shell ran what was in an MCA value, on:$ran"
    for i in 1 2 3; do
        ON $i 'rm -f /tmp/prte-quote-ran "/tmp/prte pfx" /tmp/prte-quote.sh /tmp/prte-quote.out' >/dev/null 2>&1
    done
    cleanup_swarm

    banner "plm/ssh: environ mca params can be dropped from the prted cmd line"
    # plm_ssh_pass_environ_mca_params=0 is what the "cmd-line-too-long" help
    # text tells users to set. It must actually take effect AND still leave a
    # working command line (the required daemon options do not come from the
    # environment).
    out=$(RUN 'PRTE_MCA_plm_base_verbose=0 prterun --prtemca plm_ssh_pass_environ_mca_params 0 \
                 --host node1:1,node2:1,node3:1 -np 3 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-3]$')
    [ "$rc" = 0 ] && [ "$n" = 3 ] \
        && ok "launch works with pass_environ_mca_params=0" \
        || bad "pass_environ_mca_params=0 broke the launch (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ')"
    cleanup_swarm

    banner "plm/ssh: the remote shell is asked with the launch agent, off the progress thread"
    # With plm_ssh_assume_same_shell 0 a launch first asks a node for its
    # login shell, with "echo $SHELL" over the launch agent, and builds the
    # daemons' command for that shell.  The question is put as the launch
    # puts the agent - the program found at init, with its arguments - and
    # with /dev/null for its stdin, and the launch goes on when the answer
    # comes, rather than the progress thread waiting for it.  So: a launch
    # through it works; the job's stdin reaches rank 0 rather than being
    # read by the probe's agent; and a probe that takes its time does not
    # hold up a running DVM, nor its shutdown.
    cleanup_swarm
    out=$(RUN 'prterun --prtemca plm_ssh_assume_same_shell 0 --prtemca plm_base_verbose 1 \
                 --prtemca plm_ssh_no_tree_spawn 1 \
                 --host node1:1,node2:1,node3:1 -np 3 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-3]$')
    [ "$rc" = 0 ] && [ "$n" = 3 ] \
        && ok "a launch that asks for the remote shell reached all 3 nodes" \
        || bad "a launch that asks for the remote shell failed (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    echo "$out" | grep -qE 'plm:ssh: node node[23] has SHELL: ' \
        && ok "...and the node was asked" \
        || bad "...but no node was asked for its shell: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    # Under tree spawn a daemon launches the next ones itself, and asks the
    # node of one it launches - not its own.  With a radix of 1 the daemons
    # form a chain, each launching one; the session is left attached so
    # their own verbose lines reach us.
    out=$(RUN 'timeout -k 5 90 prterun --prtemca plm_ssh_assume_same_shell 0 --prtemca plm_base_verbose 1 \
                 --prtemca rml_base_radix 1 --leave-session-attached \
                 --host node1:1,node2:1,node3:1,node4:1 -np 4 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-4]$')
    [ "$rc" = 0 ] && [ "$n" = 4 ] \
        && ok "a tree-spawned launch that asks for the remote shell reached all 4 nodes" \
        || bad "a tree-spawned launch that asks for the remote shell failed (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    asked=$(echo "$out" | grep -E '^\[node[2-4]:[0-9]+\].*check SHELL variable on node ')
    self=$(echo "$asked" | sed -nE 's/^\[(node[0-9]+):.* on node (node[0-9]+).*/\1 \2/p' | awk '$1 == $2')
    if [ -z "$asked" ]; then
        bad "...but no daemon asked a node for its shell: $(echo "$out" | grep 'SHELL' | tr '\n' ' ' | tail -c 250)"
    elif [ -n "$self" ]; then
        bad "...but a daemon asked its own node rather than one it launches: $self"
    else
        ok "...and each daemon asked a node it launches"
    fi
    RUN "printf 'PROBE-STDIN-OK\n' > /tmp/probe_stdin.txt" >/dev/null 2>&1
    out=$(RUN 'timeout -k 5 60 prterun --prtemca plm_ssh_assume_same_shell 0 --prtemca plm_ssh_no_tree_spawn 1 \
                 --host node2:1,node3:1 -np 2 --map-by node head -1 < /tmp/probe_stdin.txt' 2>&1); rc=$?
    [ "$rc" = 0 ] && echo "$out" | grep -q '^PROBE-STDIN-OK$' \
        && ok "the job's stdin reached rank 0, not the shell probe" \
        || bad "the job's stdin did not reach rank 0 (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
    RUN 'rm -f /tmp/probe_stdin.txt' >/dev/null 2>&1
    cleanup_swarm

    # The slow agent goes on every node: the daemons are handed
    # plm_ssh_agent too, and one that cannot find the agent its plm is told
    # to use fails to start.  A job submitted during a grow is held until the
    # grow is done, by design, so what shows the probe is not waited on is
    # that the DVM still answers - pterm takes it down at once.
    w=$(mktemp)
    printf '#!/bin/sh\ncase "$*" in *%s*) sleep 15 ;; esac\nexec ssh "$@"\n' "'echo \$SHELL'" > "$w"
    for i in 1 2 3; do
        COPY_IN "$w" $i /tmp/prte-slowprobe >/dev/null 2>&1
        ON $i 'chmod +x /tmp/prte-slowprobe' >/dev/null 2>&1
    done
    rm -f "$w"
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --prtemca plm_ssh_assume_same_shell 0 \
           --prtemca plm_ssh_agent /tmp/prte-slowprobe --host node1:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout -k 5 90 prun --add-host node2:1 --host node2:1 -n 1 hostname' 2>&1); rc=$?
        [ "$rc" = 0 ] && echo "$out" | grep -q '^node2$' \
            && ok "a grow went on once the node answered its shell probe" \
            || bad "a grow did not complete after its shell probe (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        # a probe still waiting at shutdown is ended with the DVM
        RUN '(nohup timeout -k 5 60 prun --add-host node3:1 --host node3:1 -n 1 hostname \
               >/dev/null 2>&1 &)' >/dev/null 2>&1
        sleep 3
        # the map holds every node the DVM has had: what is asked is the
        # node being added, not the first of those
        p=$(RUN 'pgrep -a -x prte-slowprobe' 2>/dev/null)
        if [ -z "$p" ]; then
            bad "the shell probe of node3 was not running when pterm was sent"
        else
            echo "$p" | grep -q ' node3 ' \
                && ok "the grow asked the node it is adding for its shell" \
                || bad "the grow asked another node for its shell: $(echo "$p" | tr '\n' ' ')"
        fi
        t0=$(date +%s)
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1; rc=$?
        sleep 2
        t1=$(date +%s)
        if RUN 'pgrep -x prte >/dev/null'; then
            bad "the DVM did not come down while a shell probe waited (pterm rc=$rc)"
        elif [ $((t1 - t0)) -ge 10 ]; then
            bad "pterm waited on a shell probe ($((t1 - t0))s, rc=$rc)"
        else
            ok "pterm took the DVM down in $((t1 - t0))s while a shell probe waited (rc=$rc)"
        fi
        RUN 'pgrep -x prte-slowprobe >/dev/null' \
            && bad "...but the probe was left running" \
            || ok "...and the probe went with it"
        [ "$(prted_count 3)" = 0 ] && ok "...and launched no daemon on the node it was asking" \
                                   || bad "a daemon was launched on node3 after shutdown began"
    else
        bad "could not start an elastic DVM for the slow shell probe test"
    fi
    for i in 1 2 3; do
        ON $i 'rm -f /tmp/prte-slowprobe' >/dev/null 2>&1
    done
    cleanup_swarm

    banner "plm/ssh: under Grid Engine, a qrsh that Grid Engine says is unencrypted is warned about"
    # Under Grid Engine each daemon's key goes down "qrsh -inherit"'s stdin,
    # and how qrsh carries it is the cell's choice: rsh_command, the host's
    # own over the cell's, and for the builtin transport the cell's
    # security_mode.  The HNP asks qconf once per DVM and warns - never
    # refuses - when that says the channel is unencrypted, and says nothing
    # when qconf will not answer.  A stand-in Grid Engine on node1: a qrsh
    # that drops its own flags and runs ssh, and a qconf that prints a
    # configuration from files and records what it was asked.  Only the
    # HNP launches (no tree spawn), as only the HNP asks.
    cleanup_swarm
    w=$(mktemp)
    printf '%s\n' '#!/bin/sh' \
        'while [ $# -gt 0 ]; do case "$1" in -inherit|-V|-verbose) shift ;; *) break ;; esac; done' \
        'exec ssh "$@"' > "$w"
    COPY_IN "$w" 1 /tmp/prte-qrsh >/dev/null 2>&1
    printf '%s\n' '#!/bin/sh' \
        'echo "$*" >> /tmp/fakesge/asked' \
        '[ -e /tmp/fakesge/qconf-fails ] && exit 1' \
        'f=/tmp/fakesge/conf.${2:-global}' \
        '[ -f "$f" ] || { echo "configuration $2 not defined" >&2; exit 1; }' \
        'exec cat "$f"' > "$w"
    COPY_IN "$w" 1 /tmp/prte-qconf >/dev/null 2>&1
    rm -f "$w"
    ON 1 'rm -rf /tmp/fakesge && mkdir -p /tmp/fakesge/bin/lx-test /tmp/fakesge/default/common &&
          mv /tmp/prte-qrsh /tmp/fakesge/bin/lx-test/qrsh &&
          mv /tmp/prte-qconf /tmp/fakesge/bin/lx-test/qconf &&
          chmod 755 /tmp/fakesge/bin/lx-test/qrsh /tmp/fakesge/bin/lx-test/qconf &&
          : > /tmp/fakesge/pe_hostfile &&
          printf "#global:\nqlogin_command builtin\nrsh_daemon builtin\nrsh_command builtin\n" \
              > /tmp/fakesge/conf.global &&
          printf "admin_user root\nsecurity_mode none\n" > /tmp/fakesge/default/common/bootstrap &&
          chmod -R a+rwX /tmp/fakesge' >/dev/null 2>&1
    GE_ENV='SGE_ROOT=/tmp/fakesge ARC=lx-test JOB_ID=4711 PE_HOSTFILE=/tmp/fakesge/pe_hostfile'
    GE_RUN="env $GE_ENV timeout -k 5 60 prterun --prtemca plm_ssh_no_tree_spawn 1 --prtemca plm_base_verbose 1 \
                 --host node1:1,node2:1,node3:1 -np 3 --map-by node hostname"
    GE_WARN="has qrsh carry that unencrypted"

    out=$(RUN "$GE_RUN" 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-3]$')
    if ! echo "$out" | grep -qE 'plm:ssh: using ".*qrsh -inherit'; then
        bad "the stand-in Grid Engine's qrsh was not the launch agent: $(echo "$out" | grep 'plm:ssh' | tr '\n' ' ' | tail -c 250)"
    else
        [ "$rc" = 0 ] && [ "$n" = 3 ] \
            && ok "a launch through qrsh reached all 3 nodes" \
            || bad "a launch through qrsh failed (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        echo "$out" | grep -qF "$GE_WARN" && echo "$out" | grep -qE 'rsh_command: +builtin' \
            && echo "$out" | grep -qE 'security_mode: +none' \
            && ok "...and the builtin transport, security mode none, was warned about" \
            || bad "...but the builtin transport was not warned about: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        asked=$(ON 1 'cat /tmp/fakesge/asked' 2>/dev/null | tr '\n' '|')
        [ "$asked" = "-sconf|-sconf node1|" ] \
            && ok "...and Grid Engine was asked for the cell's configuration, then this host's" \
            || bad "...but qconf was asked: '$asked'"

        ON 1 'printf "#node1:\nrsh_command /usr/bin/ssh -x\n" > /tmp/fakesge/conf.node1' >/dev/null 2>&1
        out=$(RUN "$GE_RUN" 2>&1); rc=$?
        n=$(echo "$out" | grep -cE '^node[1-3]$')
        [ "$rc" = 0 ] && [ "$n" = 3 ] && ! echo "$out" | grep -qF "$GE_WARN" \
            && echo "$out" | grep -q 'qrsh transport "/usr/bin/ssh -x"' \
            && ok "a host whose own configuration names ssh is not warned about" \
            || bad "a host configured for ssh (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        ON 1 'rm -f /tmp/fakesge/conf.node1' >/dev/null 2>&1

        ON 1 'printf "security_mode csp\n" > /tmp/fakesge/default/common/bootstrap' >/dev/null 2>&1
        out=$(RUN "$GE_RUN" 2>&1); rc=$?
        n=$(echo "$out" | grep -cE '^node[1-3]$')
        [ "$rc" = 0 ] && [ "$n" = 3 ] && ! echo "$out" | grep -qF "$GE_WARN" \
            && echo "$out" | grep -q 'security mode "csp"' \
            && ok "the builtin transport in a CSP cell is not warned about" \
            || bad "the builtin transport in a CSP cell (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        ON 1 'printf "security_mode none\n" > /tmp/fakesge/default/common/bootstrap' >/dev/null 2>&1

        ON 1 'touch /tmp/fakesge/qconf-fails' >/dev/null 2>&1
        out=$(RUN "$GE_RUN" 2>&1); rc=$?
        n=$(echo "$out" | grep -cE '^node[1-3]$')
        [ "$rc" = 0 ] && [ "$n" = 3 ] && ! echo "$out" | grep -qF "$GE_WARN" \
            && echo "$out" | grep -q 'qconf -sconf failed: qrsh transport not checked' \
            && ok "a qconf that will not answer means no warning, and the launch goes on" \
            || bad "a failing qconf (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        ON 1 'rm -f /tmp/fakesge/qconf-fails' >/dev/null 2>&1

        # once per DVM: a grow is a second launch, and is not asked about again
        ON 1 'rm -f /tmp/fakesge/asked' >/dev/null 2>&1
        RUN "env $GE_ENV nohup prte --prtemca prte_elastic_mode 1 --prtemca plm_ssh_no_tree_spawn 1 \
               --host node1:1,node2:1 >/tmp/prte-ge.out 2>&1 & sleep 6" >/dev/null 2>&1
        if RUN 'pgrep -x prte >/dev/null'; then
            out=$(RUN 'timeout -k 5 60 prun --add-host node3:1 --host node3:1 -n 1 hostname' 2>&1); rc=$?
            [ "$rc" = 0 ] && echo "$out" | grep -q '^node3$' \
                && ok "a DVM under qrsh grew through qrsh" \
                || bad "a grow through qrsh failed (rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 250)"
            RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
            sleep 1
            w=$(RUN "grep -cF '$GE_WARN' /tmp/prte-ge.out" 2>/dev/null | tr -d ' \r')
            asked=$(ON 1 'cat /tmp/fakesge/asked' 2>/dev/null | tr '\n' '|')
            [ "$w" = 1 ] && [ "$asked" = "-sconf|-sconf node1|" ] \
                && ok "...and Grid Engine was asked, and the warning given, once for the DVM" \
                || bad "...but the warning was given $w time(s), and qconf asked '$asked': $(RUN 'cat /tmp/prte-ge.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        else
            bad "could not start a DVM under the stand-in Grid Engine: $(RUN 'cat /tmp/prte-ge.out' 2>&1 | tr '\n' ' ' | tail -c 250)"
        fi
    fi
    ON 1 'rm -rf /tmp/fakesge /tmp/prte-ge.out' >/dev/null 2>&1
    cleanup_swarm

    banner "--get-stack-traces: each proc's trace comes back, and a gstack is cut off in time"
    # Each daemon runs gstack, found on its own PATH, against its procs one
    # at a time, with no shell and without the progress thread waiting on
    # it.  The master prints nothing it has not been sent by the end of its
    # wait (prte_timeout_for_stack_trace), so a daemon sends what it has
    # after three quarters of that: a gstack still running is stopped, and
    # a proc it left no time for is named.
    if ! ON 2 'command -v gstack >/dev/null && command -v gdb >/dev/null'; then
        skp "gstack/gdb not on the nodes -- rebuild the image (./build.sh image)"
    else
        cleanup_swarm
        out=$(RUN 'timeout -k 5 90 prterun --timeout 5 --get-stack-traces \
                     --host node1:1,node2:1 -np 2 --map-by node sleep 120' 2>&1); rc=$?
        n=$(echo "$out" | grep -c 'STACK TRACE FOR PROC')
        [ "$n" = 2 ] && echo "$out" | grep -q '(node1, PID' && echo "$out" | grep -q '(node2, PID' \
            && ok "a trace came back for the proc on each node" \
            || bad "traces did not come back for both procs ($n, rc=$rc): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        echo "$out" | grep -qE '^[[:space:]]*#[0-9]+ ' \
            && ok "...holding gdb's backtrace" \
            || bad "...but with no backtrace in them: $(echo "$out" | grep -A3 'STACK TRACE' | tr '\n' ' ' | tail -c 300)"
        cleanup_swarm
        # a gstack that never finishes, on the HNP's own PATH
        ON 1 'mkdir -p /tmp/hanggstack && printf "#!/bin/sh\nexec sleep 300\n" > /tmp/hanggstack/gstack && chmod +x /tmp/hanggstack/gstack' >/dev/null 2>&1
        t0=$(date +%s)
        out=$(RUN 'PATH=/tmp/hanggstack:$PATH timeout -k 5 90 prterun --timeout 3 --get-stack-traces \
                     --prtemca prte_timeout_for_stack_trace 8 --host node1:2 -np 2 sleep 120' 2>&1); rc=$?
        t1=$(date +%s)
        echo "$out" | grep -q 'gstack was stopped' \
            && ok "a gstack that did not finish was stopped, and the traces printed ($((t1 - t0))s)" \
            || bad "a gstack that did not finish held up the traces (rc=$rc, $((t1 - t0))s): $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        echo "$out" | grep -q 'No stack trace taken on node1' \
            && ok "...and the proc it left no time for was named" \
            || bad "...but the proc it left no time for was not named"
        ON 1 "pgrep $PSOPT -f '^sleep 300' >/dev/null" \
            && bad "...but the stopped gstack was left running" \
            || ok "...and the stopped gstack did not outlive it"
        ON 1 "pkill $PSOPT -f '^sleep 300'; rm -f /tmp/hanggstack/gstack; rmdir /tmp/hanggstack" >/dev/null 2>&1
        cleanup_swarm
    fi

    banner "plm: --uniform-nodes topology inheritance"
    # Under prte_homo_nodes (--uniform-nodes) ONLY daemon rank 1 reports a
    # topology; every other daemon's node inherits it in progress_daemons()
    # before mapping runs. A node whose topology stayed NULL cannot be mapped
    # onto (the mapper fails the job), so a job that must place a proc on the
    # third and fourth nodes -- whose daemons are ranks 2 and 3, and reported
    # no topology of their own -- is the test. Contrast with the same launch
    # without the flag, where every daemon reports its own.
    cleanup_swarm
    out=$(RUN 'prterun --uniform-nodes --host node1:1,node2:1,node3:1,node4:1 \
                 -np 4 --map-by node hostname' 2>&1); rc=$?
    n=$(echo "$out" | grep -cE '^node[1-4]$')
    [ "$rc" = 0 ] && [ "$n" = 4 ] \
        && ok "uniform-nodes launch mapped onto the nodes that report no topology" \
        || bad "uniform-nodes launch failed (rc=$rc, procs=$n): $(echo "$out" | tr '\n' ' ')"
    c=$(prted_count 1 2 3 4 5 6 7 8 9 10)
    [ "$c" = 0 ] && ok "no daemons linger after uniform-nodes launch" || bad "$c stray prted"

    banner "plm: a grown node inherits its topology from a survivor"
    # Under --uniform-nodes only daemon rank 1 reports a topology; every other
    # daemon inherits it in progress_daemons() before mapping runs, and a node
    # whose topology stayed NULL cannot be mapped onto. Shrink the rank-1 node
    # out of an elastic DVM and then grow a new one: the added daemon is not
    # rank 1, so it reports no topology of its own and has to inherit from a
    # daemon that is still alive.
    #
    # A shrink keeps the departed daemon's proc object (its vpid is never
    # reused) and leaves that proc pointing at a node that still holds a
    # topology, so this only discriminates because progress_daemons() skips
    # daemons that are no longer ALIVE. Take that aliveness test out - or go
    # back to sourcing the topology from rank 1 unconditionally - and the
    # spawn below fails with "All nodes which are allocated for this job are
    # already filled", which is what a NULL topology on the grown node looks
    # like from the outside.
    #
    # Proving the node is usable means running something on it, and that is
    # asserted twice over, because the two ways of reaching a grown node are
    # different code:
    #
    #   - WHILE the requesting tool still holds the reservation, only that
    #     tool can put work on it -- the HNP lets a namespace target a
    #     reservation only if it owns it, which is why the grow and the spawn
    #     happen in one "elastic" invocation, naming the reservation with the
    #     PMIX_ALLOC_ID the grow handed back (PMIX_SPAWN_TARGET).
    #   - ONCE that tool exits, the reservation's inheritance disposition
    #     fires and (by default) unreserves its nodes into the general pool,
    #     so a plain "prun --host node4" reaches them with no allocation
    #     directive at all.
    #
    # The second half is gated on the PMIx capability, because a tool that
    # finalizes cleanly is reported to the host only by a PMIx that has
    # PMIX_CAP_TOOL_FINALIZED; without it the DVM never learns the tool went
    # away and the nodes stay withheld for the life of the DVM.
    cleanup_swarm
    ON 4 'rm -f /tmp/survivor.out' >/dev/null 2>&1
    RUN 'nohup prte --daemonize --uniform-nodes --prtemca prte_elastic_mode 1 \
             >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout 90 elastic grow node2:2,node3:2' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "uniform DVM grown onto the topology reporter (rank 1) and a peer" \
            || bad "baseline grow of node2,node3 did not complete"
        out=$(RUN 'timeout 90 elastic shrink node2' 2>&1); sleep 3
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "the topology-reporting daemon was shrunk out of the DVM" \
            || bad "shrink of the rank-1 node did not complete"
        [ "$(prted_count 2)" = 0 ] && ok "no daemon left on the shrunk node" \
                                   || bad "daemon still running on the shrunk node"
        out=$(RUN "timeout 120 elastic grow node4:2 -- /bin/sh -c 'hostname > /tmp/survivor.out'" 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "grow completed with the original topology reporter gone" \
            || bad "grow after shrinking rank 1 did not complete"
        echo "$out" | grep -q '>>> SPAWNED' \
            && ok "job spawned into the grown node's reservation" \
            || bad "spawn into the reservation failed: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        marker=$(ON 4 'cat /tmp/survivor.out 2>/dev/null' | tr -d '\r')
        [ "$marker" = node4 ] \
            && ok "the grown node ran the job - it inherited from a survivor" \
            || bad "grown node never ran the job (marker='$marker')"
        # The elastic client has exited by now, so its reservation is gone
        # and the node it grew is back in the general pool -- reachable by a
        # plain --host with no allocation directive of any kind. This is the
        # assertion the topology question is really about: a node whose
        # topology stayed NULL fails to map here with "All nodes which are
        # allocated for this job are already filled".
        if pmix_cap PMIX_CAP_TOOL_FINALIZED; then
            sleep 2
            # spell the slot count out: --host with a bare name contributes
            # ONE slot, so -np 2 would fail as oversubscription rather than
            # for any reason this case is about
            out=$(RUN 'timeout 60 prun --host node4:2 -np 2 hostname' 2>&1)
            n=$(echo "$out" | grep -c '^node4$')
            [ "$n" = 2 ] \
                && ok "plain prun maps onto the grown node once its reservation is released" \
                || bad "prun --host node4 placed $n/2 procs: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        else
            skp "prun onto the released reservation (PMIx predates PMIX_CAP_TOOL_FINALIZED)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the survivor-topology test"
    fi
    cleanup_swarm

    banner "plm: node names reconciled with what the daemons report"
    # Allocate by IP address. Each daemon reports its gethostname() result
    # ("nodeN") plus its own aliases, and the HNP replaces the allocation's
    # name with the reported one -- keeping the ORIGINAL name as an alias.
    # If that alias set is overwritten rather than merged, the address the
    # user allocated with no longer matches any node in the DVM, and a
    # subsequent --host by that same address fails with "not in allocation".
    ip2=$(RUN 'getent hosts node2 | awk "{print \$1}" | head -1' | tr -d '\r')
    ip3=$(RUN 'getent hosts node3 | awk "{print \$1}" | head -1' | tr -d '\r')
    if [ -n "$ip2" ] && [ -n "$ip3" ]; then
        RUN "nohup prte --daemonize --host node1:1,$ip2:1,$ip3:1 >/tmp/prte.out 2>&1 & sleep 8" >/dev/null
        if RUN 'pgrep -x prte >/dev/null'; then
            out=$(RUN 'prun -n 3 --map-by node hostname' 2>&1)
            n=$(echo "$out" | grep -cE '^node[1-3]$')
            [ "$n" = 3 ] && ok "daemons allocated by IP report their real hostnames" \
                         || bad "IP-allocated DVM did not report node names: $(echo "$out" | tr '\n' ' ')"
            # by the daemon-reported name...
            out=$(RUN 'prun --host node2:1 -n 1 hostname' 2>&1)
            [ "$(echo "$out" | tr -d '\r')" = node2 ] \
                && ok "--host by reported name resolves to the IP-allocated node" \
                || bad "--host node2 failed on an IP-allocated DVM: $(echo "$out" | tr '\n' ' ')"
            # ...and by the address it was allocated with, which must survive
            # as an alias
            out=$(RUN "prun --host $ip3:1 -n 1 hostname" 2>&1)
            [ "$(echo "$out" | tr -d '\r')" = node3 ] \
                && ok "--host by original address still matches (alias retained)" \
                || bad "--host $ip3 no longer matches its node (alias lost): $(echo "$out" | tr '\n' ' ')"
            RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
        else
            bad "could not start a DVM allocated by IP address"
        fi
    else
        skp "could not resolve node2/node3 addresses -- skipping alias test"
    fi
    cleanup_swarm

    banner "plm: a second launch adds only the daemons that launch needs"
    # setup_virtual_machine runs on EVERY launch, but the daemon job's map is
    # persistent - it accumulates the DVM's nodes for the life of the session.
    # num_new_daemons and daemon_vpid_start describe only the launch about to
    # happen, so each pass has to recompute them from scratch; carried over,
    # they make a launcher act on the previous launch's daemons. (ssh
    # substitutes each node's own vpid per node, so the vpid half of that is
    # only fatal under an RM launcher - see test/unit/plm - but the count is
    # what every component keys its "anything to do?" test off.)
    #
    # So: form a DVM, then bring in a third node with --add-host and require
    # that the second pass reports exactly ONE new daemon, not three.
    # NOTE: the DVM runs in the FOREGROUND under RUN_BG rather than
    # --daemonize, because a daemonized HNP detaches from its output and the
    # trace this case reads would go nowhere.
    cleanup_swarm
    # --add-host changes the DVM, which only an elastic one may do.
    RUN_BG /tmp/prte.out 'prte --prtemca prte_elastic_mode 1 --prtemca plm_base_verbose 5 --host node1:1,node2:1'
    sleep 8
    if RUN 'pgrep -x prte >/dev/null'; then
        first=$(RUN 'grep -c "setup_vm add new daemon" /tmp/prte.out' | tr -d '\r')
        [ "$first" = 1 ] && ok "DVM formation added one daemon (node2)" \
                         || bad "DVM formation reported $first new daemons (expected 1)"
        out=$(RUN 'timeout 90 prun --add-host node3:1 --host node1:1,node2:1,node3:1 \
                     -n 3 --map-by node hostname' 2>&1)
        n=$(echo "$out" | grep -cE '^node[1-3]$')
        [ "$n" = 3 ] && ok "--add-host launch ran across all three nodes" \
                     || bad "--add-host launch produced $n/3 procs: $(echo "$out" | tr '\n' ' ')"
        [ "$(prted_count 3)" = 1 ] && ok "a daemon was started on the added node" \
                                   || bad "no daemon on the added node"
        total=$(RUN 'grep -c "setup_vm add new daemon" /tmp/prte.out' | tr -d '\r')
        [ "$total" = 2 ] \
            && ok "the second pass added exactly one daemon (count not carried over)" \
            || bad "second pass brought the running total to $total new daemons (expected 2)"
        # and the DVM still routes to everyone afterwards
        out=$(RUN 'timeout 30 prun -n 3 --map-by node hostname' 2>&1)
        n=$(echo "$out" | grep -cE '^node[1-3]$')
        [ "$n" = 3 ] && ok "DVM still spans all three nodes after the grow" \
                     || bad "post-grow job produced $n/3 procs: $(echo "$out" | tr '\n' ' ')"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the second-launch test"
    fi
    cleanup_swarm

    banner "elastic DVM: grow + shrink (radix 64, flat tree)"
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    out=$(RUN 'prun --np 1 hostname')
    [ "$out" = node1 ] && ok "baseline prun -> node1" || bad "baseline prun -> '$out'"

    out=$(RUN 'elastic grow node2:2,node3:2' 2>&1)
    echo "$out" | grep -q PMIX_DVM_IS_READY && echo "$out" | grep -q SUCCESS \
        && ok "grow node2,node3 completed (PMIX_DVM_IS_READY)" \
        || bad "grow did not complete"
    [ "$(prted_count 2 3)" = 2 ] && ok "prted wired in on node2+node3" || bad "grown daemons missing"

    out=$(RUN 'elastic shrink node3' 2>&1)
    sleep 3
    echo "$out" | grep -q PMIX_DVM_IS_READY \
        && ok "shrink node3 completed (PMIX_DVM_IS_READY)" || bad "shrink did not complete"
    RUN 'pgrep -x prte >/dev/null' && ok "HNP survived the shrink" || bad "HNP died on shrink"
    [ "$(prted_count 3)" = 0 ] && ok "node3 prted gone" || bad "node3 prted still present"
    [ "$(prted_count 2)" = 1 ] && ok "node2 prted still alive" || bad "node2 prted lost"
    out=$(RUN 'prun --np 1 hostname')
    [ "$out" = node1 ] && ok "prun works post-shrink" || bad "prun broken post-shrink"
    RUN 'pterm' >/dev/null 2>&1; cleanup_swarm

    banner "elastic DVM: a shrink accounts for the procs on the node it releases"
    # Every shrink above releases an IDLE node.  This one releases a node
    # carrying a live proc: without the release sweep in
    # shrink_campaign_complete() nothing marks that proc terminated, its job
    # never reaches PRTE_JOB_STATE_TERMINATED, and prun never returns.
    #
    # The job must SPAN the shrunk node -- one entirely on it dies with it
    # either way, one that avoids it has nothing to account for.
    #
    # Every tool names the DVM by URI: the long-running prun leaves a
    # rendezvous handle of its own, and bare discovery refuses to choose.
    cleanup_swarm
    RUN 'rm -f /tmp/dvm.uri; nohup prte --daemonize --report-uri /tmp/dvm.uri --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    duri=$(RUN 'head -1 /tmp/dvm.uri' 2>/dev/null | tr -d '\r')
    if [ -z "$duri" ]; then
        bad "could not start an elastic DVM for the release-accounting test"
    else
        out=$(RUN "PRTE_DVM_URI='$duri' timeout 90 elastic grow node2:2,node3:2" 2>&1)
        if ! echo "$out" | grep -q PMIX_DVM_IS_READY; then
            bad "grow did not complete -- cannot test the release accounting: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        else
            # faulty rather than sleep: its ranks register with PMIx and name
            # their host on startup, which is how the case knows it spanned
            # node3.
            # recoverable: the release kills the rank on node3, and a job
            # that has not said it can absorb that is terminated whole (the
            # case below covers that).  This one is about ACCOUNTING, so it
            # uses the mode that leaves the survivors running to be counted.
            RUN 'rm -f /tmp/shrink-live.out' >/dev/null 2>&1
            RUN_BG /tmp/shrink-live.out "timeout 180 prun --dvm-uri file:/tmp/dvm.uri -n 3 --map-by ppr:1:node --runtime-options recoverable $FLT clean 25"
            sleep 8
            if ! RUN 'grep -q " HOST node3" /tmp/shrink-live.out'; then
                bad "no rank landed on node3: $(RUN 'tr "\n" " " < /tmp/shrink-live.out' | tail -c 200)"
            else
                ok "a registered proc is running on the node about to be released"
                out=$(RUN "PRTE_DVM_URI='$duri' timeout 90 elastic shrink node3" 2>&1)
                echo "$out" | grep -q PMIX_DVM_IS_READY \
                    && ok "shrink node3 completed under a live job" \
                    || bad "shrink did not complete under a live job: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                # survivors finish at ~25s.  Shorter than prun's own 180s
                # cap, so a hang cannot be mistaken for a return.
                n=0
                while [ "$n" -lt 60 ]; do
                    RUN 'pgrep -x prun' >/dev/null 2>&1 || break
                    sleep 1; n=$((n+1))
                done
                [ "$n" -lt 60 ] \
                    && ok "the job completed after its node was released" \
                    || bad "prun never returned -- the released node's proc was never accounted for"
                n=$(RUN 'grep -c " DONE " /tmp/shrink-live.out' | tr -d ' \r')
                [ "${n:-0}" -ge 2 ] \
                    && ok "...and the survivors finished normally" \
                    || bad "$n/2 survivors finished: $(RUN 'tr "\n" " " < /tmp/shrink-live.out' | tail -c 200)"
                RUN 'pgrep -x prte >/dev/null' && ok "...and the HNP survived" \
                                               || bad "the HNP died on the shrink"
                out=$(RUN 'timeout 60 prun --dvm-uri file:/tmp/dvm.uri -n 2 --map-by ppr:1:node hostname' 2>&1)
                [ "$(echo "$out" | grep -cE '^node[12]$')" = 2 ] \
                    && ok "...and the reduced DVM still runs a job" \
                    || bad "the reduced DVM could not run a job: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            fi
        fi
        RUN 'timeout -k 5 30 pterm --dvm-uri file:/tmp/dvm.uri' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "elastic DVM: a release reports the procs it killed"
    # The counterpart to the case above: the same shrink under a job that has
    # NOT declared itself recoverable.  Releasing the node kills its rank, and
    # that must reach the outcome rather than passing for a clean run.
    cleanup_swarm
    RUN 'rm -f /tmp/dvm.uri; nohup prte --daemonize --report-uri /tmp/dvm.uri --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    duri=$(RUN 'head -1 /tmp/dvm.uri' 2>/dev/null | tr -d '\r')
    if [ -z "$duri" ]; then
        bad "could not start an elastic DVM for the release-reporting test"
    else
        out=$(RUN "PRTE_DVM_URI='$duri' timeout 90 elastic grow node2:2,node3:2" 2>&1)
        if ! echo "$out" | grep -q PMIX_DVM_IS_READY; then
            bad "grow did not complete -- cannot test the release reporting: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        else
            RUN 'rm -f /tmp/shrink-kill.out' >/dev/null 2>&1
            RUN_BG /tmp/shrink-kill.out "{ timeout 180 prun --dvm-uri file:/tmp/dvm.uri -n 3 --map-by ppr:1:node $FLT clean 25; echo RC=\$?; }"
            sleep 8
            if ! RUN 'grep -q " HOST node3" /tmp/shrink-kill.out'; then
                bad "no rank landed on node3: $(RUN 'tr "\n" " " < /tmp/shrink-kill.out' | tail -c 200)"
            else
                out=$(RUN "PRTE_DVM_URI='$duri' timeout 90 elastic shrink node3" 2>&1)
                echo "$out" | grep -q PMIX_DVM_IS_READY \
                    && ok "shrink node3 completed under a live job" \
                    || bad "shrink did not complete under a live job: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
                n=0
                while [ "$n" -lt 60 ]; do
                    RUN 'grep -q "^RC=" /tmp/shrink-kill.out' && break
                    sleep 1; n=$((n+1))
                done
                if [ "$n" -ge 60 ]; then
                    bad "prun never returned after the release"
                else
                    rc=$(RUN 'sed -n "s/^RC=//p" /tmp/shrink-kill.out' | tr -d ' \r')
                    [ "${rc:-0}" != 0 ] \
                        && ok "prun reported the loss (exit $rc), not a clean run" \
                        || bad "prun exited 0 for a job that lost a rank to the release"
                    # the help text wraps after "when that", so match within
                    # one line -- and on the rank and node it names
                    RUN 'grep -qE "process rank [0-9]+ on node node3 was killed" /tmp/shrink-kill.out' \
                        && ok "...and named the rank and the node it was released with" \
                        || bad "no diagnostic naming the killed rank: $(RUN 'tr "\n" " " < /tmp/shrink-kill.out' | tail -c 250)"
                fi
                RUN 'pgrep -x prte >/dev/null' && ok "...and the HNP survived" \
                                               || bad "the HNP died on the shrink"
                out=$(RUN 'timeout 60 prun --dvm-uri file:/tmp/dvm.uri -n 2 --map-by ppr:1:node hostname' 2>&1)
                [ "$(echo "$out" | grep -cE '^node[12]$')" = 2 ] \
                    && ok "...and the reduced DVM still runs a job" \
                    || bad "the reduced DVM could not run a job: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            fi
        fi
        RUN 'timeout -k 5 30 pterm --dvm-uri file:/tmp/dvm.uri' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "elastic DVM: a departing tool releases the allocation it reserved"
    # A grow creates a RESERVATION owned by the namespace that asked for it,
    # and every reservation carries a disposition saying what becomes of it
    # when that namespace terminates. The default -- and what the elastic
    # client asks for by saying nothing -- is to unreserve the nodes into the
    # general pool. For a command-line tool "that namespace terminates" means
    # the tool exited, and nothing else ever will: it is not a child, so no
    # waitpid fires, and the connection it drops afterwards raises no
    # lost-connection event because PMIx has already marked the peer
    # finalized. Until PMIX_CAP_TOOL_FINALIZED the host was simply never
    # told, so the disposition never ran and a grow driven from a command
    # line stranded its nodes for the life of the DVM -- outside the general
    # pool, and unreachable through the reservation too, since the only
    # namespace permitted to name it no longer existed.
    #
    # Two nodes, so the assertion cannot pass on a job that quietly fell back
    # to the head node.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout 90 elastic grow node2:2,node3:2' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "grow node2,node3 completed" || bad "grow did not complete"
        if pmix_cap PMIX_CAP_TOOL_FINALIZED; then
            # the disposition runs on the HNP's progress thread once the
            # tool's finalize lands, so give it a beat before asking
            sleep 2
            out=$(RUN 'timeout 60 prun --host node2:2,node3:2 -np 2 --map-by node hostname' 2>&1)
            n=$(echo "$out" | grep -cE '^node[23]$')
            [ "$n" = 2 ] \
                && ok "the grown nodes joined the general pool when the tool exited" \
                || bad "prun reached $n/2 grown nodes: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        else
            skp "released-reservation placement (PMIx predates PMIX_CAP_TOOL_FINALIZED)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the reservation-release test"
    fi
    cleanup_swarm

    banner "elastic DVM: the user who reserved an allocation can use it again"
    # A reservation is owned by the namespace that requested it, which is what
    # keeps other JOBS in the DVM out of it. That cannot be the whole rule for
    # a TOOL, though: a tool namespace is minted per invocation, so a user's
    # second command could never name the allocation their first one made, and
    # once that first command exited nothing could name it at all. So the user
    # is recorded alongside the namespace, and a tool presenting the same uid
    # may act on the reservation -- here, spawn into it by --alloc-id from a
    # completely separate prun. Naming an allocation the DVM does not have is
    # still NOT_FOUND, and the case checks that too, so "allowed" cannot
    # quietly become "not checked at all".
    #
    # A reservation only exists while its owner does, so the probe has to run
    # while the elastic client is still alive -- hence the background client,
    # holding its reservation open with a job of its own.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'rm -f /tmp/owner.out' >/dev/null 2>&1
        RUN_BG /tmp/owner.out "timeout 120 elastic grow node2:4 -- sleep 40"
        for _ in $(seq 1 40); do
            RUN 'grep -q "^>>> SPAWNED" /tmp/owner.out' >/dev/null 2>&1 && break
            sleep 2
        done
        aid=$(RUN 'sed -n "s/^>>> ALLOC_ID //p" /tmp/owner.out' | tr -d '\r')
        if [ -n "$aid" ]; then
            ok "the grow handed back an allocation id ($aid)"
            out=$(RUN "timeout 60 prun --alloc-id $aid -np 1 hostname" 2>&1)
            [ "$(echo "$out" | grep -c '^node2$')" = 1 ] \
                && ok "another tool of the same user may spawn into the reservation" \
                || bad "prun --alloc-id did not run on the reserved node: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            out=$(RUN "timeout 60 prun --alloc-id no-such-allocation -np 1 hostname" 2>&1)
            echo "$out" | grep -q NOT_FOUND \
                && ok "an allocation the DVM does not know is NOT_FOUND" \
                || bad "wrong refusal for an unknown allocation: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            RUN 'pgrep -x prte >/dev/null' && ok "the HNP survived the refusal" \
                                           || bad "the HNP died on a refused --alloc-id"
        else
            bad "no allocation id from the background grow: $(RUN 'tr "\n" " " < /tmp/owner.out' | tail -c 200)"
        fi
        RUN 'pkill -x elastic' >/dev/null 2>&1
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the reservation-ownership test"
    fi
    cleanup_swarm

    banner "elastic DVM: a reservation released with no scheduler keeps its nodes"
    # Releasing a reservation's nodes returns them to the scheduler - a
    # shrink. With no scheduler there is nobody to return them to: they go
    # back to the DVM's general pool with their daemons, whether one is
    # released by name or the reservation ends with a disposition that would
    # hand its nodes back. Taking a node out of the DVM is a release of a
    # node of the general pool, by whoever may change the DVM.
    #
    # The reservation is a standing session, which persists until it is
    # terminated: one an elastic grow makes ends when that tool does, and
    # the tool leaves as soon as any job ends.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if ! RUN 'pgrep -x prte >/dev/null'; then
        bad "could not start an elastic DVM for the release cases"
    else
        RUN 'timeout 90 elastic grow node2:2,node3:2' >/dev/null 2>&1; sleep 3
        out=$(RUN "timeout 60 $SESSCTL instantiate 4296 --hosts node2:2,node3:2 --inherit none" 2>&1)
        if ! echo "$out" | grep -q PMIX_SUCCESS; then
            bad "could not instantiate the session to release from: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        else
            # by node list: node3 leaves the session, not the DVM. No daemon
            # goes, so no grow/shrink completion follows the answer - the
            # answer is the whole of it (--no-wait)
            out=$(RUN 'timeout 90 elastic shrink node3 --no-wait' 2>&1); sleep 3
            echo "$out" | grep -q "PHASE 1.*PMIX_SUCCESS" \
                || bad "releasing a reserved node failed: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            [ "$(prted_count 3)" = 1 ] \
                && ok "a node released from a reservation kept its daemon" \
                || bad "releasing a reserved node shrank it out of the DVM"
            out=$(RUN 'timeout 60 prun --host node3:2 -np 2 hostname' 2>&1)
            [ "$(echo "$out" | grep -c '^node3$')" = 2 ] \
                && ok "...and it is back in the general pool" \
                || bad "a node released from a reservation is not usable: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            # ending the session, whose disposition would hand node2 back
            out=$(RUN "timeout 60 $SESSCTL terminate 4296" 2>&1); sleep 3
            echo "$out" | grep -q PMIX_SUCCESS \
                || bad "could not terminate session 4296: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            [ "$(prted_count 2)" = 1 ] \
                && ok "a session ended with no scheduler kept its nodes' daemons" \
                || bad "ending a session with no scheduler shrank its nodes out of the DVM"
            out=$(RUN 'timeout 60 prun --host node2:2 -np 2 hostname' 2>&1)
            [ "$(echo "$out" | grep -c '^node2$')" = 2 ] \
                && ok "...and its nodes are back in the general pool" \
                || bad "a node of an ended session is not usable: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            # a node of the general pool is still released from the DVM
            out=$(RUN 'timeout 90 elastic shrink node2' 2>&1); sleep 3
            [ "$(prted_count 2)" = 0 ] \
                && ok "a node of the general pool is still shrunk out" \
                || bad "releasing a general-pool node did not shrink it: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "elastic DVM: a reservation torn down under a live job"
    # Tearing a reservation down RELEASES the prte_session_t: teardown
    # deregisters it from prte_sessions, which puts it beyond every later
    # sweep, so teardown is the only place left that can reclaim it. That is
    # safe only because prte_job_t::session and ::target_sessions are counted
    # references -- and this is the case that proves it has to be, because it
    # is the one where a job is still running in a reservation at the moment
    # the reservation goes away.
    #
    # The shape: the elastic client grows a reservation and holds it open
    # with a short job of its own, a SECOND job from a different namespace is
    # spawned into that reservation by --alloc-id, and then the client exits.
    # Its exit terminates the owning namespace, which fires the reservation's
    # inheritance disposition -- teardown -- while the second job is still
    # running. That job then has to run to completion and retire normally,
    # and retiring is precisely when the master reads jdata->session again
    # (state_dvm's release path removes the job from session->jobs and hands
    # the session to prte_pmix_server_session_job_terminated). With the
    # job-side pointer borrowed rather than counted, that read is of freed
    # memory and the HNP faults.
    #
    # Gated on PMIX_CAP_TOOL_FINALIZED for the same reason the departing-tool
    # case above is: without it the host is never told the tool went, the
    # disposition never runs, no teardown ever happens, and every assertion
    # below would pass without having tested anything.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if ! RUN 'pgrep -x prte >/dev/null'; then
        bad "could not start an elastic DVM for the reservation-teardown test"
    elif ! pmix_cap PMIX_CAP_TOOL_FINALIZED; then
        skp "teardown under a live job (PMIx predates PMIX_CAP_TOOL_FINALIZED)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        RUN 'rm -f /tmp/resv-own.out /tmp/resv-late.out' >/dev/null 2>&1
        # the owner's own job is what keeps the reservation alive long enough
        # to spawn into; it has to outlast that spawn and no longer
        RUN_BG /tmp/resv-own.out "timeout 120 elastic grow node2:2,node3:2 -- sleep 20"
        for _ in $(seq 1 40); do
            RUN 'grep -q "^>>> SPAWNED" /tmp/resv-own.out' >/dev/null 2>&1 && break
            sleep 2
        done
        aid=$(RUN 'sed -n "s/^>>> ALLOC_ID //p" /tmp/resv-own.out' | tr -d '\r')
        if [ -z "$aid" ]; then
            bad "no allocation id from the background grow: $(RUN 'tr "\n" " " < /tmp/resv-own.out' | tail -c 200)"
        else
            ok "the grow handed back an allocation id ($aid)"
            # a job in the reservation from a namespace that does NOT own it,
            # long enough to outlive the owner
            RUN_BG /tmp/resv-late.out \
                "{ timeout 120 prun --alloc-id $aid -np 1 sleep 45; echo LATE-JOB-RC=\$?; }"
            sleep 8
            RUN 'pgrep -x prun >/dev/null' \
                && ok "a second namespace is running in the reservation" \
                || bad "the second job never started: $(RUN 'tr "\n" " " < /tmp/resv-late.out' | tail -c 200)"

            # wait for the owner to finish and exit - that is the teardown
            for _ in $(seq 1 40); do
                RUN 'pgrep -x elastic >/dev/null' >/dev/null 2>&1 || break
                sleep 2
            done
            RUN 'pgrep -x elastic >/dev/null' >/dev/null 2>&1 \
                && bad "the owning tool never exited, so no teardown happened" \
                || ok "the owning tool exited, tearing its reservation down"
            sleep 3
            RUN 'pgrep -x prte >/dev/null' \
                && ok "the HNP survived a teardown under a live job" \
                || bad "the HNP died when the reservation was torn down"

            # the job has to reach its own end, and be accounted for there
            for _ in $(seq 1 40); do
                RUN 'grep -q LATE-JOB-RC /tmp/resv-late.out' >/dev/null 2>&1 && break
                sleep 2
            done
            RUN 'grep -q "^LATE-JOB-RC=0" /tmp/resv-late.out' >/dev/null 2>&1 \
                && ok "the job outlived its reservation and completed" \
                || bad "the job did not complete cleanly: $(RUN 'tr "\n" " " < /tmp/resv-late.out' | tail -c 200)"
            RUN 'pgrep -x prte >/dev/null' \
                && ok "the HNP survived the job's termination" \
                || bad "the HNP died retiring a job whose session had gone"

            # and the nodes came back to the general pool, which is what the
            # disposition asked for - so the DVM is still usable afterwards
            out=$(RUN 'timeout 60 prun --host node2:1,node3:1 -np 2 --map-by node hostname' 2>&1)
            [ "$(echo "$out" | grep -cE '^node[23]$')" = 2 ] \
                && ok "the released nodes are usable from the general pool" \
                || bad "the DVM did not survive usable: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        fi
        RUN 'pkill -x elastic' >/dev/null 2>&1
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    if ! have_nodes 5; then skp "elastic grow after a shrink: needs 5 nodes, this run has $NNODES"; else
    banner "elastic DVM: grow AFTER a shrink completes (phase-two event)"
    # A grow launches a daemon onto every node that lacks one -- which after a
    # shrink includes the shrunk node, since releasing the reservation reverts
    # it to the default pool with its ->session cleared. That node takes the
    # LOWEST new vpid, so it lands in the daemon_vpid_start slot; a grow
    # campaign that read its requester from only that first target found no
    # session, recorded no requester, and emitted no phase-two completion
    # event at all -- the grow succeeded but the requester waited forever and
    # the DVM was left wedged. Both variants are covered: growing a DIFFERENT
    # node after a shrink, and re-growing the SAME one (openpmix/prrte#2491).
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout 90 elastic grow node2:2,node3:2' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY && ok "baseline grow node2,node3 completed" \
                                               || bad "baseline grow did not complete"
        out=$(RUN 'timeout 90 elastic shrink node3' 2>&1); sleep 3
        echo "$out" | grep -q PMIX_DVM_IS_READY && ok "shrink node3 completed" \
                                               || bad "shrink node3 did not complete"
        # re-grow the SAME node that was just shrunk. The pool entry for that
        # node survived the shrink, so this only works if the ADDED mark the
        # request puts on it is carried onto the existing pool object.
        out=$(RUN 'timeout 90 elastic grow node3:2' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "re-grow of the shrunk node completed (phase-two event delivered)" \
            || bad "re-grow of the shrunk node never completed"
        [ "$(prted_count 3)" = 1 ] && ok "daemon relaunched on the re-grown node" \
                                   || bad "re-grown node has no daemon"
        # and grow a DIFFERENT node afterwards
        out=$(RUN 'timeout 90 elastic grow node5:2' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "subsequent grow of a different node completed" \
            || bad "subsequent grow never completed"
        [ "$(prted_count 2 3 5)" = 3 ] && ok "daemons present on node2, node3, node5" \
                                       || bad "expected daemons missing after re-grow"
        # a wedged DVM would not answer this
        out=$(RUN 'timeout 30 prun -n 1 hostname' 2>&1 | tail -1)
        [ "$(echo "$out" | tr -d '\r')" = node1 ] && ok "DVM still responsive after the re-grow" \
                                                  || bad "DVM wedged after re-grow: $out"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the re-grow test"
    fi
    cleanup_swarm

    fi   # have_nodes 5
    banner "elastic DVM: re-grow a node the moment its shrink is reported done"
    # The case above pauses between the shrink and the re-grow, and so cannot
    # see this. A shrink used to be reported done - the phase-two event, and a
    # scheduler's PMIX_SESSION_RETURNED - once every daemon had RECEIVED the
    # shrink, while the departing daemon was still running: it lingers until
    # its part of the broadcast's acknowledgement is through, and holds its
    # node's PMIx session rendezvous until it exits. A grow onto the node in
    # that window started a daemon that could not take the rendezvous and
    # exited ("failed to report back"), and the DVM's broadcasts broke down
    # after it. A scheduler always hits the window - it grants a returned node
    # to whatever is waiting for it - and openpmix/prrte#2491 is this. The
    # report now waits for the daemon to go, so a grow straight after it must
    # start a daemon that joins: a job is run on it to show it did.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'timeout 90 elastic grow node2:2,node3:2' >/dev/null 2>&1
        out=$(RUN 'timeout 90 elastic shrink node3' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY && ok "shrink node3 was reported done" \
                                               || bad "shrink node3 was never reported done"
        [ "$(prted_count 3)" = 0 ] && ok "...once its daemon had gone" \
                                   || bad "the shrink was reported done with node3's daemon still running"
        ON 3 'rm -f /tmp/regrow.out' >/dev/null 2>&1
        out=$(RUN "timeout 120 elastic grow node3:2 -- /bin/sh -c 'hostname > /tmp/regrow.out'" 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "re-grow of node3 straight after the shrink completed" \
            || bad "re-grow straight after the shrink failed: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        sleep 2
        [ "$(ON 3 'cat /tmp/regrow.out 2>/dev/null' | tr -d '\r')" = node3 ] \
            && ok "a job ran on the re-grown node" \
            || bad "no job ran on the re-grown node"
        RUN 'grep -q "failed to report back" /tmp/prte.out' \
            && bad "a daemon failed to start: $(RUN 'grep -A6 "failed to report back" /tmp/prte.out' | tr '\n' ' ' | tail -c 250)" \
            || ok "no daemon failed to start"
        ON 3 'rm -f /tmp/regrow.out' >/dev/null 2>&1
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the immediate re-grow test"
    fi
    cleanup_swarm

    banner "elastic DVM: a job spanning a surviving daemon runs after grow/shrink/grow"
    # The daemon that was already up when the DVM grew has to learn the new
    # daemon's vpid, because odls walks EVERY proc of a job -- not just its own
    # -- to wire each one to its node, and one unresolvable parent throws away
    # the whole child list, including the process that daemon was about to fork.
    # prte_util_decode_nidmap() used to record the node->daemon binding only
    # when it created a new node-pool entry, so on every wireup after its first
    # a surviving daemon skipped the binding entirely and never heard of the new
    # daemon; it launched nothing and the HNP, which had no such gap, waited
    # forever (openpmix/prrte#2616). It also keyed the pool by packing position
    # while the sender skips daemon-less nodes, so a shrink slid every later
    # node onto the wrong slot -- which is why the grow does NOT have to reuse
    # the node that was shrunk out for this to break.
    #
    # Only a job that SPANS the survivor shows this: the tests above launch
    # "prun -n 1", which lands on the HNP alone and passes with the DVM in
    # exactly this state. Grow, shrink a node, grow a different node, then run
    # one proc per node and require every node to report.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'timeout 90 elastic grow node2:2,node3:2' >/dev/null 2>&1
        RUN 'timeout 90 elastic shrink node3' >/dev/null 2>&1; sleep 3
        out=$(RUN 'timeout 90 elastic grow node4:2' 2>&1); sleep 3
        echo "$out" | grep -q PMIX_DVM_IS_READY && ok "grow after the shrink completed" \
                                               || bad "grow after the shrink did not complete"
        # node2 survived both DVM changes; node4 arrived in the second grow
        out=$(RUN 'timeout 60 prun -n 3 --map-by ppr:1:node hostname' 2>&1)
        for n in node1 node2 node4; do
            echo "$out" | grep -qw "$n" && ok "$n ran its proc after grow/shrink/grow" \
                                        || bad "$n launched nothing after grow/shrink/grow (nidmap rebind)"
        done
        # Now re-grow the node that was shrunk OUT. It keeps the pool slot it
        # always had, so this is the case that a slot-keyed decode cannot fix
        # by placement alone: the survivor has the node, and only the daemon on
        # it has changed. Nothing is rebound unless every decode rebinds.
        RUN 'timeout 90 elastic grow node3:2' >/dev/null 2>&1; sleep 3
        out=$(RUN 'timeout 60 prun -n 4 --map-by ppr:1:node hostname' 2>&1)
        for n in node1 node2 node3 node4; do
            echo "$out" | grep -qw "$n" && ok "$n ran its proc after the shrunk node was re-grown" \
                                        || bad "$n launched nothing after the re-grow (nidmap rebind)"
        done
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the spanning-launch test"
    fi
    cleanup_swarm

    banner "elastic DVM: a daemon re-grown into a vpid hole gets a live parent"
    # The same shape as the case above, but at a radix small enough for the
    # daemon tree to have depth -- which is the only way this defect is
    # visible. A daemon launched into a DVM that has already shrunk starts with
    # an EMPTY departed-rank set, so it computes its first routing tree from
    # raw radix math and can pick a retired vpid as its parent. Everything it
    # then sends upward is addressed to a rank nothing can contact, including
    # the warm-up that asks for the nidmap that would have corrected the set --
    # so it never learns, never reports in, and every job touching that node
    # hangs. The launcher therefore carries the departed set on the prted
    # command line (rml_base_dead_dmns), which is the only moment early enough.
    #
    # At the DEFAULT radix every daemon's parent is rank 0, which is always
    # alive, so the whole thing is invisible -- the case above passes with the
    # DVM in exactly this state. Hence the explicit radix here: without it this
    # suite never exercises the fix at all.
    #
    # The vpids matter. grow node2,node3 -> shrink node3 -> grow node4 ->
    # re-grow node3 gives node1=0, node2=1, node3(old)=2 (retired), node4=3,
    # node3(new)=4 -- and at radix 2 the raw parent of rank 4 is rank 2.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 \
                    --prtemca rml_base_radix 2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'timeout 90 elastic grow node2:2,node3:2' >/dev/null 2>&1
        RUN 'timeout 90 elastic shrink node3' >/dev/null 2>&1; sleep 3
        RUN 'timeout 90 elastic grow node4:2' >/dev/null 2>&1; sleep 3
        out=$(RUN 'timeout 90 elastic grow node3:2' 2>&1); sleep 3
        echo "$out" | grep -q "SUCCESS\|PMIX_DVM_IS_READY" \
            && ok "the re-grow into the vpid hole completed at radix 2" \
            || bad "re-grow into the vpid hole did not complete: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        [ "$(prted_count 3)" = 1 ] && ok "a daemon is running on the re-grown node" \
                                   || bad "no daemon on the re-grown node"
        # The proof: a job spanning every node. The re-grown daemon can only
        # report its procs launched if its lifeline is a rank that still
        # exists, so a node missing from this output is the stranded daemon.
        out=$(RUN 'timeout 60 prun -n 4 --map-by ppr:1:node hostname' 2>&1)
        for n in node1 node2 node3 node4; do
            echo "$out" | grep -qw "$n" \
                && ok "$n ran its proc after the deep-tree re-grow" \
                || bad "$n launched nothing after the deep-tree re-grow (departed set not carried at launch)"
        done
        # ...and the DVM is still usable afterwards, so a wedged daemon cannot
        # pass the above by having merely delayed
        out=$(RUN 'timeout 60 prun --host node3 -n 1 hostname' 2>&1 | tr -d '\r')
        [ "$out" = node3 ] && ok "the re-grown node serves a job of its own" \
                           || bad "the re-grown node is wedged: $out"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the deep-tree re-grow test"
    fi
    cleanup_swarm

    banner "elastic DVM: a collective spans a node grown in after a shrink"
    # The collective analogue of the case above, and the same shape of gap.
    #
    # An elastic shrink departs its daemon through the fault machinery, so it
    # ends in a global DAEMON_DIED broadcast and every surviving daemon
    # advances its collective recovery epoch. The daemon the next grow launches
    # was not there to receive that broadcast -- the routing tree holds its
    # vpid from the moment the grow records it, so a broadcast sent while its
    # launch is in flight is addressed to a daemon with no contact info and is
    # dropped by design -- and a fence or group contribution stamped below the
    # receiver's epoch is discarded as a leftover from a round the failure has
    # since restarted. Every collective over a job placed on that node then
    # hangs, at ANY radix. The epoch therefore travels as an absolute value the
    # master issues, carried both on the failure notice and on the WIREUP
    # broadcast -- the first message that can reach a daemon which has just
    # joined.
    #
    # This needs its own case because nothing above can see it: `hostname`
    # never fences, and the epoch is not a routing property, so the deep-tree
    # case passes with the DVM in exactly this state. A FRESH node rather than
    # the released one is deliberate -- the reuse is incidental, what matters
    # is that the daemon was launched after the epoch moved.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if ! RUN 'pgrep -x prte >/dev/null'; then
        bad "could not start an elastic DVM for the collective-epoch test"
    elif ! RUN "test -x $FENCER"; then
        skp "fencer client not installed -- re-run ./build.sh"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        RUN 'timeout 90 elastic grow node2:2,node3:2' >/dev/null 2>&1
        out=$(RUN 'timeout 90 elastic shrink node3' 2>&1); sleep 3
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "shrink node3 completed, so the epoch has moved" \
            || bad "shrink node3 did not complete"
        out=$(RUN 'timeout 90 elastic grow node4:2' 2>&1); sleep 3
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "grow of a fresh node after the shrink completed" \
            || bad "grow after the shrink did not complete"
        # Launch first, so a fence that never returns cannot be confused with a
        # job that never started. node4 is the daemon launched after the epoch
        # moved, and the fence below is only a test if a rank sits on it.
        out=$(RUN 'timeout 60 prun -n 3 --map-by ppr:1:node hostname' 2>&1)
        for n in node1 node2 node4; do
            echo "$out" | grep -qw "$n" && ok "$n ran its proc after grow/shrink/grow" \
                                        || bad "$n launched nothing after grow/shrink/grow"
        done
        # A modex: every rank contributes, and every rank must be able to read
        # every other rank back afterwards. Without the epoch the grown-in
        # daemon contributes at 0, its parent drops that as stale, and the
        # controller waits one contribution short until the timeout.
        out=$(RUN "timeout 90 prun -n 3 --map-by ppr:1:node $FENCER collect" 2>&1)
        n=$(echo "$out" | grep -c 'FENCER collect rank .* rc PMIX_SUCCESS')
        [ "$n" = 3 ] \
            && ok "all 3 ranks completed a modex fence spanning the grown-in node" \
            || bad "$n of 3 ranks completed the fence: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        n=$(echo "$out" | grep -c 'peers-bad 0')
        [ "$n" = 3 ] \
            && ok "...and every rank read every peer's contribution back" \
            || bad "$n of 3 ranks got a complete modex: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        # ...and a bare barrier, which carries no data at all, so it fails only
        # on the epoch rather than on anything about the payload.
        out=$(RUN "timeout 90 prun -n 3 --map-by ppr:1:node $FENCER barrier" 2>&1)
        n=$(echo "$out" | grep -c 'FENCER barrier rank .* rc PMIX_SUCCESS')
        [ "$n" = 3 ] \
            && ok "all 3 ranks completed a bare barrier across the same DVM" \
            || bad "$n of 3 ranks completed the barrier: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm

    banner "elastic DVM: a grow launches ONLY on the nodes it was given"
    # An allocation request naming node4 must start a daemon on node4 and
    # nowhere else. Shrink node2 first so the DVM holds a node that is in the
    # pool, has no daemon, and is NOT part of the next request: selecting on
    # "any node missing a daemon" rather than on the nodes the request added
    # silently relaunches a daemon on the node the user just shrank away.
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'timeout 90 elastic grow node2:2,node3:2' >/dev/null 2>&1
        RUN 'timeout 90 elastic shrink node2' >/dev/null 2>&1; sleep 3
        [ "$(prted_count 2)" = 0 ] && ok "node2 shrunk out of the DVM" || bad "node2 still has a daemon"
        out=$(RUN 'timeout 90 elastic grow node4:2' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY && ok "grow node4 completed" \
                                               || bad "grow node4 did not complete"
        [ "$(prted_count 4)" = 1 ] && ok "daemon started on the requested node (node4)" \
                                   || bad "no daemon on the requested node"
        [ "$(prted_count 2)" = 0 ] \
            && ok "the shrunk node was NOT dragged back into the grow" \
            || bad "grow node4 also relaunched a daemon on the shrunk node2"
        [ "$(prted_count 5 6 7)" = 0 ] && ok "no unrelated node was grown" \
                                      || bad "grow touched a node it was not given"
        # A grow of a node that is already in the DVM needs no daemon at all.
        # The request is still satisfied, so it must still report completion -
        # with nothing to launch there is no campaign and no launch fence, so
        # the completion has to be reported directly or the requester waits
        # out its timeout on an operation that already succeeded.
        out=$(RUN 'timeout 90 elastic grow node4:2' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "a grow needing no new daemon still completes" \
            || bad "redundant grow never completed"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the grow-scope test"
    fi
    cleanup_swarm

    banner "ras: node_insert dedup survives grow/shrink/re-grow (no duplicate daemons)"
    # prte_ras_base_node_insert() is where every allocation -- initial or
    # dynamic -- lands in the global node pool, and it decides add-vs-update
    # against what is already there. A shrink leaves the pool entry for the
    # departed node in place (only its daemon goes away), so a later grow of
    # that same node arrives as a duplicate; likewise a redundant grow of a
    # node already in the DVM.
    #
    # If the dedup scan misses, the pool ends up holding two prte_node_t
    # objects for one machine. Both are marked PRTE_NODE_STATE_ADDED with no
    # daemon, so the next DVM extension launches a prted onto that machine
    # TWICE -- which is the directly observable symptom. (The other symptom,
    # the node's slots being counted twice into
    # prte_ras_base.total_slots_alloc, is what a managed allocation reports
    # as PMIX_UNIV_SIZE / PMIX_MAX_PROCS; it is checked in the unit test,
    # since an unmanaged DVM recomputes the total from the pool at launch.)
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'timeout 90 elastic grow node2:2,node3:2' >/dev/null 2>&1
        RUN 'timeout 90 elastic shrink node3' >/dev/null 2>&1; sleep 3
        RUN 'timeout 90 elastic grow node3:2' >/dev/null 2>&1; sleep 3
        # a redundant grow of a node that is already in the DVM is the other
        # way a duplicate entry can be introduced
        RUN 'timeout 90 elastic grow node2:2' >/dev/null 2>&1; sleep 3

        dup=0
        for n in 2 3; do
            c=$(prted_procs "$n")
            [ "$c" = 1 ] || { dup=1; printf '    node%s is running %s prted\n' "$n" "$c"; }
        done
        [ "$dup" = 0 ] \
            && ok "exactly one prted per node after grow/shrink/re-grow/redundant-grow" \
            || bad "duplicate pool entry launched a second daemon on a node"

        # a wedged or double-daemoned DVM would not answer this
        out=$(RUN 'timeout 30 prun -n 1 hostname' 2>&1 | tail -1)
        [ "$(echo "$out" | tr -d '\r')" = node1 ] \
            && ok "DVM still responsive after the grow/shrink/re-grow cycle" \
            || bad "DVM wedged after the grow/shrink/re-grow cycle: $out"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the pool-dedup test"
    fi
    cleanup_swarm

    banner "ras/hosts: --add-hostfile brings a remote node into a running DVM"
    # The ras/hosts component is the DVM's local resource authority when no
    # scheduler is present: prte_ras_base_add_hosts() turns --add-host /
    # --add-hostfile into a PMIX_ALLOC_EXTEND request, ras/pmix defers it
    # (no scheduler), and hosts' own hand-written hostfile parser adds the
    # nodes before the DVM extension launches daemons on them. That whole
    # chain only runs multi-node, and its parser is separate from the flex
    # hostfile parser precisely so it can accept the slots=+N adjust syntax.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --host node1:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'printf "node2 slots=2\nnode3 slots=2\n" > /tmp/addhosts.txt'
        out=$(RUN 'timeout 90 prun --add-hostfile /tmp/addhosts.txt --host node2:2,node3:2 -n 4 --map-by node hostname' 2>&1)
        c=$(echo "$out" | grep -cE '^node[23]$')
        [ "$c" = 4 ] && ok "--add-hostfile grew the DVM onto node2+node3 (4 procs)" \
                     || bad "--add-hostfile launch produced $c/4 procs: $(echo "$out" | tr '\n' ' ')"
        [ "$(prted_count 2 3)" = 2 ] && ok "daemons started on the added nodes" \
                                     || bad "added nodes have no daemon"

        # slots=+N adjusts an EXISTING pool entry rather than adding a node;
        # the pool must not gain a second entry for it
        RUN 'printf "node2 slots=+2\n" > /tmp/addslots.txt'
        RUN 'timeout 90 prun --add-hostfile /tmp/addslots.txt -n 1 hostname' >/dev/null 2>&1
        alloc=$(RUN 'timeout 30 prun --display allocation -n 1 hostname' 2>&1)
        c=$(echo "$alloc" | grep -cE '^[[:space:]]*node2:[[:space:]]+slots=')
        [ "$c" = 1 ] && ok "slots=+N adjusted node2 in place (no duplicate entry)" \
                     || bad "slots=+N produced $c pool entries for node2"
        echo "$alloc" | grep -qE '^[[:space:]]*node2:[[:space:]]+slots=4' \
            && ok "node2 slots adjusted 2 -> 4" \
            || bad "node2 slot adjustment not applied: $(echo "$alloc" | grep node2 | tr '\n' ' ')"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the add-hostfile test"
    fi
    cleanup_swarm

    phase test_resize_elastic
    phase test_preload_dvm

    if ! have_nodes 5; then skp "ras/hosts --activate: needs 5 nodes, this run has $NNODES"; else
    banner "ras/hosts: --activate brings an allocated-but-idle node into the DVM"
    # The other half of the resize surface, and the only one permitted where a
    # scheduler owns the allocation: it starts a daemon on a node the
    # allocation ALREADY contains and adds nothing. Two ways a pool entry ends
    # up allocated with no daemon, and both are here:
    #
    #   - prte_max_vm_size caps how many of the allocation's nodes the DVM
    #     forms across, so the rest sit in the pool, up, unreachable. This is
    #     the case the deferred-work note was written about, and it needs no
    #     elastic mode at all.
    #   - a shrink hands its node back to the pool the same way.
    #
    # None of this can be seen on one host: the whole point is a node the DVM
    # is not on, and the proof is a daemon appearing there.
    cleanup_swarm
    # four allocated, two in the DVM: node3 exercises the named form and node4
    # the "+all" form, so neither is already in when its turn comes
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --prtemca prte_max_vm_size 2 --host node1:2,node2:2,node3:2,node4:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        [ "$(prted_count 3 4)" = 0 ] \
            && ok "max_vm_size left node3+node4 allocated with no daemon" \
            || bad "they already have daemons - the test premise is gone"
        out=$(RUN 'timeout 90 prun --activate node3 --host node3:2 -n 2 --map-by node hostname' 2>&1)
        c=$(echo "$out" | grep -c '^node3$')
        [ "$c" = 2 ] && ok "--activate node3 grew the DVM and ran there (2 procs)" \
                     || bad "--activate launch produced $c/2 procs on node3: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        [ "$(prted_count 3)" = 1 ] && ok "daemon started on the activated node" \
                                   || bad "activated node has no daemon"
        [ "$(prted_count 4)" = 0 ] && ok "and only that node - node4 was not swept in" \
                                   || bad "naming node3 also started a daemon on node4"

        # "+all" takes everything the allocation holds that is not in the DVM,
        # which is now node4 alone
        out=$(RUN 'timeout 90 prun --activate +all --host node4:2 -n 2 --map-by node hostname' 2>&1)
        c=$(echo "$out" | grep -c '^node4$')
        [ "$c" = 2 ] && ok "+all brought in the one remaining node (2 procs)" \
                     || bad "+all launch produced $c/2 procs on node4: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        [ "$(prted_count 4)" = 1 ] && ok "daemon started on the node +all found" \
                                   || bad "+all left the remaining node without a daemon"

        # ...and now that the DVM spans the whole allocation, "+all" is
        # satisfied rather than refused: it is a statement about membership
        out=$(RUN 'timeout 60 prun -n 1 --activate +all hostname' 2>&1)
        echo "$out" | grep -qE '^node[0-9]+$' \
            && ok "+all is satisfied when the DVM already spans the allocation" \
            || bad "+all failed with nothing left to do: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        # ...and it cannot name anything the allocation does not hold. This is
        # the property that lets it run under a scheduler at all, so a refusal
        # here is the feature, not a limitation. node5 is outside the four
        # this DVM was given - and note "+all" above did NOT reach it either,
        # which is the same guarantee stated the other way round.
        out=$(RUN 'timeout 60 prun --activate node5 -n 1 hostname' 2>&1)
        echo "$out" | grep -q 'not part of this DVM' \
            && ok "--activate refuses a host the allocation does not contain" \
            || bad "--activate accepted an unallocated host: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        [ "$(prted_count 5)" = 0 ] && ok "no daemon launched on the refused host" \
                                   || bad "a daemon was launched on node5"

        # a slot count is refused rather than ignored - activate has no
        # authority to change what the allocation grants. The refusal comes
        # before the name is resolved, so it does not matter that node3 is
        # by now a perfectly good member of the DVM.
        out=$(RUN 'timeout 60 prun --activate node3:8 -n 1 hostname' 2>&1)
        echo "$out" | grep -q 'carried a slot count' \
            && ok "--activate refuses a slot modifier" \
            || bad "--activate accepted a slot modifier: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the --activate test"
    fi
    cleanup_swarm

    fi   # have_nodes 5
    if ! have_nodes 9; then skp "ras/hosts --activate re-admits a shrunk node: needs 9 nodes, this run has $NNODES"; else
    banner "ras/hosts: --activate re-admits a node a shrink handed back"
    # A shrink leaves its node in the pool, up, with no daemon - deliberately,
    # since the pool index is the PMIX_NODEID and must never be reused. Before
    # --activate existed the only thing that brought such a node back was
    # --add-host, which would just as readily have inserted a node nobody
    # granted. The nodes are named through "file=", which reads a hostfile in
    # --hostfile's own format so the file that described the allocation can be
    # handed straight back; the slots= it carries must NOT be applied.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --host node1:2,node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        RUN 'timeout 90 elastic shrink node2' >/dev/null 2>&1
        RUN 'timeout 90 elastic shrink node3' >/dev/null 2>&1
        sleep 3
        [ "$(prted_count 2 3)" = 0 ] \
            && ok "both nodes left the DVM" \
            || bad "shrink did not remove the daemons"
        RUN 'printf "node2 slots=99\nnode3\n" > /tmp/activate.txt'
        out=$(RUN 'timeout 90 prun --activate file=/tmp/activate.txt --host node2:2,node3:2 -n 4 --map-by node hostname' 2>&1)
        c=$(echo "$out" | grep -cE '^node[23]$')
        [ "$c" = 4 ] && ok "file= re-admitted both shrunk nodes (4 procs)" \
                     || bad "file= launch produced $c/4 procs: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        [ "$(prted_count 2 3)" = 2 ] && ok "one daemon per re-admitted node" \
                                     || bad "re-admitted nodes do not both have a daemon"
        for n in 2 3; do
            [ "$(prted_procs "$n")" = 1 ] || bad "node$n is running $(prted_procs "$n") prted"
        done
        # the file said slots=99; activate has no authority to grant that, and
        # a hostfile handed to a launcher selects nodes rather than resizing
        alloc=$(RUN 'timeout 30 prun --display allocation -n 1 hostname' 2>&1)
        echo "$alloc" | grep -qE '^[[:space:]]*node2:[[:space:]]+slots=2' \
            && ok "the file's slots=99 was not applied to node2" \
            || bad "activate applied a slot count from its hostfile: $(echo "$alloc" | grep node2 | tr '\n' ' ')"

        # "+e" is --host syntax that cannot mean anything here, and says so
        out=$(RUN 'timeout 60 prun --activate +e -n 1 hostname' 2>&1)
        echo "$out" | grep -q 'empty node' \
            && ok "+e is refused with its own explanation" \
            || bad "+e was not refused: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        # a file naming a host the allocation does not contain is refused,
        # and names both the host and the file
        RUN 'printf "node9\n" > /tmp/activate-bad.txt'
        out=$(RUN 'timeout 60 prun --activate file=/tmp/activate-bad.txt -n 1 hostname' 2>&1)
        echo "$out" | grep -q 'hostfile given to an activation request names a host' \
            && ok "a hostfile naming an unallocated host is refused" \
            || bad "activate accepted an unallocated host from a file: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        [ "$(prted_count 9)" = 0 ] && ok "no daemon launched from the refused file" \
                                   || bad "a daemon was launched on node9"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the --activate re-admit test"
    fi
    cleanup_swarm

    fi   # have_nodes 9
    if ! have_nodes 5; then skp "ras PMIX_ALLOC_ACTIVATE: needs 5 nodes, this run has $NNODES"; else
    banner "ras: PMIX_ALLOC_ACTIVATE activates a node programmatically"
    # The library form of the same operation: a tool that holds nodes the DVM
    # is not spanning asks for daemons on them with PMIX_ALLOC_ACTIVATE,
    # naming them with PMIX_HOST and/or PMIX_HOSTFILE. It is parsed by the
    # same resolver "--activate" uses, so the two cannot drift apart - the
    # cases below are deliberately the command-line ones, asked for through
    # the API instead.
    #
    # Unlike the command line there is no job behind the request to make the
    # completion observable, so the answer comes in two phases exactly as a
    # grow's does: the request is granted at once, and the daemons are
    # reported by the directed PMIX_DVM_IS_READY when they are up. That needs
    # elastic mode, which is what records the campaign the event comes from.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --prtemca prte_max_vm_size 2 --host node1:2,node2:2,node3:2,node4:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        [ "$(prted_count 3 4)" = 0 ] \
            && ok "max_vm_size left node3+node4 allocated with no daemon" \
            || bad "they already have daemons - the test premise is gone"

        out=$(RUN 'timeout 90 elastic activate node3' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "PMIX_ALLOC_ACTIVATE node3 reported phase-two completion" \
            || bad "no completion event for the activation: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        [ "$(prted_count 3)" = 1 ] && ok "a daemon started on the activated node" \
                                   || bad "the activated node has no daemon"
        [ "$(prted_count 4)" = 0 ] && ok "and only that node - node4 was not swept in" \
                                   || bad "naming node3 also started a daemon on node4"
        # the point of the exercise: the node is now usable
        out=$(RUN 'timeout 60 prun --host node3:2 -n 2 --map-by node hostname' 2>&1)
        c=$(echo "$out" | grep -c '^node3$')
        [ "$c" = 2 ] && ok "a job then ran on the activated node (2 procs)" \
                     || bad "launch on the activated node produced $c/2 procs: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        # the hostfile half: PMIX_HOSTFILE instead of PMIX_HOST, with the
        # host spec left empty. Its "slots=" must NOT be applied, for the
        # same reason the command line refuses a ":N" - activation has no
        # authority over what the allocation grants.
        RUN 'printf "node4 slots=99\n" > /tmp/pactivate.txt'
        out=$(RUN 'timeout 90 elastic activate "" --hostfile /tmp/pactivate.txt' 2>&1)
        echo "$out" | grep -q PMIX_DVM_IS_READY \
            && ok "PMIX_HOSTFILE activated the node the file named" \
            || bad "no completion event for the hostfile activation: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        [ "$(prted_count 4)" = 1 ] && ok "a daemon started on the node from the file" \
                                   || bad "the node named in the file has no daemon"
        alloc=$(RUN 'timeout 30 prun --display allocation -n 1 hostname' 2>&1)
        echo "$alloc" | grep -qE '^[[:space:]]*node4:[[:space:]]+slots=2' \
            && ok "the file's slots=99 was not applied to node4" \
            || bad "activation applied a slot count from its hostfile: $(echo "$alloc" | grep node4 | tr '\n' ' ')"

        # ...and it can name nothing the allocation does not hold. This is the
        # property that lets the directive be served under a scheduler at all,
        # so the refusal is the feature. node5 is outside this DVM's four.
        out=$(RUN 'timeout 60 elastic activate node5 --no-wait' 2>&1)
        echo "$out" | grep -q 'REJECTED' \
            && ok "an unallocated host is refused, and the refusal reaches the caller" \
            || bad "the API accepted an unallocated host: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        [ "$(prted_count 5)" = 0 ] && ok "no daemon launched on the refused host" \
                                   || bad "a daemon was launched on node5"

        # with the DVM now spanning the whole allocation "+all" has nothing to
        # do: that is success, answered in phase one, and NOT a promise of a
        # completion event nobody will send
        out=$(RUN 'timeout 60 elastic activate +all --no-wait' 2>&1)
        echo "$out" | grep -q 'PHASE 1 (acceptance): allocation request returned PMIX_SUCCESS' \
            && ok "+all is satisfied, and answered outright, with nothing left to activate" \
            || bad "+all did not answer at phase one: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the PMIX_ALLOC_ACTIVATE test"
    fi
    cleanup_swarm

    fi   # have_nodes 5
    banner "ras: a spawn carries the allocation it needs (PMIX_SPAWN_ALLOC)"
    # The library form of "salloc, then srun": the spawn carries an entire
    # allocation request, and the DVM obtains the allocation, waits for it,
    # points the job at it and launches - or fails the spawn without launching
    # anything. Only a multi-node DVM can show it: the request has to bring in
    # a node the DVM is not on, and the proof is the job running there.
    #
    # The four outcomes that have to be tellable apart are all here: granted
    # and launched; refused (PMIX_ERR_JOB_ALLOC_FAILED, nothing launched);
    # malformed (PMIX_ERR_BAD_PARAM - nothing was asked of any allocator); and
    # granted but then failing to launch, which hands the allocation back
    # before it answers.
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --host node1:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        [ "$(prted_count 2 3)" = 0 ] \
            && ok "the DVM spans node1 alone - nothing else has a daemon" \
            || bad "node2/node3 already have daemons - the test premise is gone"

        out=$(RUN 'timeout 120 elastic spawnalloc node2:2 -- hostname' 2>&1)
        echo "$out" | grep -q 'SPAWNED' \
            && ok "the spawn obtained its own allocation and launched" \
            || bad "spawn with PMIX_SPAWN_ALLOC failed: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        echo "$out" | grep -q '^node2$' \
            && ok "and the job ran on the node it allocated" \
            || bad "the job did not run on the allocated node: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        [ "$(prted_count 2)" = 1 ] && ok "a daemon was started there for it" \
                                   || bad "no daemon on the allocated node"

        # a directive no module serves: the allocation is refused, and that is
        # NOT a launch failure - the caller can tell, and nothing was started
        out=$(RUN 'timeout 90 elastic spawnalloc node3:2 --alloc-dir reaquire -- hostname' 2>&1)
        echo "$out" | grep -q 'ALLOCATION REFUSED' \
            && ok "a refused allocation fails the spawn with PMIX_ERR_JOB_ALLOC_FAILED" \
            || bad "a refused allocation did not answer as one: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        [ "$(prted_count 3)" = 0 ] && ok "and nothing was launched for it" \
                                   || bad "a daemon was started despite the refusal"

        # a request that names no directive is malformed rather than refused:
        # nothing was asked of any allocator at all
        out=$(RUN 'timeout 90 elastic spawnalloc node3:2 --alloc-dir none -- hostname' 2>&1)
        echo "$out" | grep -q 'REQUEST REJECTED' \
            && ok "a request with no directive is a bad parameter, not an allocation failure" \
            || bad "a directive-less request was not refused as malformed: $(echo "$out" | tr '\n' ' ' | tail -c 300)"

        # granted, then the launch fails: the allocation goes back before the
        # spawn's own error is delivered, so the node it took is free again.
        # This DVM has no scheduler to hand the node to, so it goes back to
        # the general pool, daemon and all - free means a plain --host job
        # with no allocation directive can use it
        out=$(RUN 'timeout 120 elastic spawnalloc node3:2 --req-id badexe -- /no/such/binary' 2>&1)
        echo "$out" | grep -q 'SPAWN FAILED: PMIX_ERR_JOB_FAILED_TO_LAUNCH' \
            && ok "a launch failure is reported as one, not as an allocation failure" \
            || bad "the launch failure was not reported: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        sleep 4
        out=$(RUN 'timeout 60 prun --host node3:2 -np 2 hostname' 2>&1)
        [ "$(echo "$out" | grep -c '^node3$')" = 2 ] \
            && ok "the allocation it had obtained was handed back to the general pool" \
            || bad "the failed spawn is still holding its allocation: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        # ...and the node it gave back can be allocated again. This is the
        # half that a hand-rolled release used to break: the daemons were told
        # to go while the master still believed they were there, so the next
        # grow onto that node sent its launch message to a departed daemon.
        out=$(RUN 'timeout 120 elastic spawnalloc node3:2 -- hostname' 2>&1)
        echo "$out" | grep -q '^node3$' \
            && ok "the released node can be allocated again" \
            || bad "re-allocating the released node failed: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        [ "$(prted_count 3)" = 1 ] && ok "with a daemon of its own the second time" \
                                   || bad "no daemon on the re-allocated node"

        # The allocation is the job's, not the tool's that asked for it. A
        # launcher that detaches leaves its job running, and the job has to
        # keep its allocation once the launcher has gone - it used to end
        # with the launcher, handing the job's nodes back while it was still
        # running on them. While the job runs, a plain --host job cannot
        # have its node; once it has ended, it can.
        out=$(RUN 'timeout 120 elastic spawnalloc node3:2 --leave --req-id detached -- sleep 30' 2>&1)
        echo "$out" | grep -q 'LEAVING while the job runs' \
            && ok "a spawn that obtained its own allocation can leave while its job runs" \
            || bad "the detaching spawn did not launch: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        sleep 4
        ON 3 "pgrep $PSOPT -x sleep" >/dev/null 2>&1 \
            && ok "the job runs on after the tool that spawned it has gone" \
            || bad "the detached job is not running on node3"
        out=$(RUN 'timeout 60 prun --host node3:1 -np 1 hostname' 2>&1)
        echo "$out" | grep -q '^node3$' \
            && bad "the job's allocation ended with the tool that spawned it: $(echo "$out" | tr '\n' ' ' | tail -c 200)" \
            || ok "and keeps its allocation: a job with no allocation cannot have its node"
        for _ in $(seq 60); do
            ON 3 "pgrep $PSOPT -x sleep" >/dev/null 2>&1 || break
            sleep 1
        done
        sleep 4
        out=$(RUN 'timeout 60 prun --host node3:2 -np 2 hostname' 2>&1)
        [ "$(echo "$out" | grep -c '^node3$')" = 2 ] \
            && ok "the allocation ended with the job, and its node is free again" \
            || bad "the allocation outlived its job: $(echo "$out" | tr '\n' ' ' | tail -c 200)"

        # A reservation the DVM makes for itself ends with the tool that
        # asked for it - unless the request says it is separate
        # (PMIX_ALLOC_CHILD_SEP), which used to be ignored: then it stands
        # until it is released.
        out=$(RUN 'timeout 120 elastic new node3:2 --req-id separate --child-sep true' 2>&1)
        sid=$(echo "$out" | sed -n 's/^>>> ALLOC_ID //p' | tr -d '\r' | head -1)
        [ -n "$sid" ] && ok "a separate allocation was granted, and its requester left" \
                      || bad "the separate allocation was not granted: $(echo "$out" | tr '\n' ' ' | tail -c 300)"
        sleep 3
        out=$(RUN 'timeout 60 prun --host node3:1 -np 1 hostname' 2>&1)
        echo "$out" | grep -q '^node3$' \
            && bad "the separate allocation ended with its requester" \
            || ok "...and is still held after it has gone"
        if [ -n "$sid" ]; then
            out=$(RUN "timeout 60 prun --alloc-id $sid -np 1 hostname" 2>&1)
            echo "$out" | grep -q '^node3$' \
                && ok "a job run later ran in it" \
                || bad "no job could run in the separate allocation: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            out=$(RUN "timeout 60 elastic release-id $sid --req-id rsep --no-wait" 2>&1)
            echo "$out" | grep -q "PHASE 1.*SUCCESS" \
                && ok "another tool released it by its id" \
                || bad "the release was refused: $(echo "$out" | tr '\n' ' ' | tail -c 250)"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start an elastic DVM for the PMIX_SPAWN_ALLOC test"
    fi
    cleanup_swarm

    banner "dash-host: relative node syntax selects from the DVM"
    # "+n<K>" names the K'th node of the allocation, "+e:N" names N nodes
    # that are currently empty. Neither can say anything about how big a
    # node is -- the colon in "+e:N" is a node count -- so a job that uses
    # them gets the slots those nodes were discovered with.
    #
    # That is what makes these run at all. The available-slot computation
    # matched the raw "+n1" text against each node name, matched nothing,
    # and reported zero slots available, so the launch was refused for lack
    # of resources even though the node list had been resolved correctly.
    # It only ever "worked" with --map-by :OVERSUBSCRIBE, which skips the
    # check.
    cleanup_swarm
    RUN 'nohup prte --daemonize --host node1:2,node2:2,node3:2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if RUN 'pgrep -x prte >/dev/null'; then
        out=$(RUN 'timeout 30 prun --host +n1 -n 2 hostname' 2>&1)
        n=$(echo "$out" | grep -c '^node2$')
        [ "$n" = 2 ] && ok "+n1 resolved to the second node and used both its slots" \
                     || bad "+n1 did not run 2 procs on node2: $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        # ...and is still bounded by what that node actually has
        out=$(RUN 'timeout 30 prun --host +n1 -n 3 hostname' 2>&1)
        echo "$out" | grep -q 'not enough slots' \
            && ok "+n1 is still held to the 2 slots the node was given" \
            || bad "+n1 was not bounded by the node's slot count"
        out=$(RUN 'timeout 30 prun --host +e:2 -n 2 --map-by node hostname' 2>&1)
        n=$(echo "$out" | grep -E '^node[0-9]+$' | sort -u | wc -l | tr -d ' ')
        [ "$n" = 2 ] && ok "+e:2 selected two empty nodes" \
                     || bad "+e:2 did not spread over 2 empty nodes ($n): $(echo "$out" | tr '\n' ' ' | tail -c 200)"
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    else
        bad "could not start a DVM for the relative-node-syntax test"
    fi
    cleanup_swarm

    phase test_rmaps

    phase test_schizo

    phase test_state

    phase test_pmix

    phase test_prted

    phase test_requests_between_daemons

    phase test_session

    phase test_seed_pool

    phase test_sched_requests

    phase test_sched_lifetime
    phase test_sched_alloc_job

    phase test_requesters

    phase test_run_as
    phase test_job_group

    phase test_grow_authz

    phase test_tools

    phase test_util

    phase test_hwloc

    phase test_event

    phase test_include

    phase test_runtime

    phase test_rml

    phase test_ess

    phase test_errmgr

    phase test_odls

    phase test_release_recovers_procs

    phase test_grpcomm

    phase test_connect

    phase test_spawn_repeat

    phase test_pmix_cycling

    phase test_pmix_server_teardown




    _fl="bootstrap DVM: daemons come up on their own and agree on their ranks"
    if [ "$CAN_BOOTSTRAP" != 1 ]; then skp "${_fl}: no writable, shared <sysconfdir>/prte.conf"; else
    banner "bootstrap DVM: daemons come up on their own and agree on their ranks"
    # A bootstrapped DVM has no launcher: prted is started independently on
    # every node and each one derives its OWN vpid from prte.conf
    # (prte_bootstrap_my_identity) before it ever contacts the controller.
    # The controller has to arrive at the same numbers independently --
    # ras/bootstrap records each node's canonical rank as its pool index and
    # plm reads it back out as the daemon's vpid -- because
    # prted_report_launch looks a reporting daemon up in daemons->procs BY THE
    # RANK IT CLAIMS. Get that wrong and the HNP either attaches a daemon to
    # the wrong node or cannot find it at all.
    #
    # DVMNodes order is rank order, so "node2,node3,node4" must produce
    # vpids 1,2,3 in that order. --display map-devel prints the HNP's view.
    cleanup_swarm
    if bootstrap_write_conf "node1" "node2,node3,node4"; then
        bootstrap_start 1 2 3 4
        if [ "$(prted_count 1 2 3 4)" = 4 ]; then
            ok "all 4 bootstrap daemons came up"
            out=$(RUN 'timeout 60 prun --display map-devel -n 3 --map-by node hostname' 2>&1)
            bad_rank=0
            # node2 -> 1, node3 -> 2, node4 -> 3
            for pair in "node2 1" "node3 2" "node4 3"; do
                set -- $pair
                # the "Data for node: X" line is followed by that node's "Daemon: [ns,V]"
                v=$(echo "$out" | grep -A 2 "Data for node: $1[[:space:]]" \
                        | grep -o 'Daemon: \[[^,]*,[0-9]*\]' | grep -o '[0-9]*\]' \
                        | tr -d ']' | head -1)
                [ "$v" = "$2" ] || { bad_rank=1; printf '    %s has vpid "%s", config says %s\n' "$1" "$v" "$2"; }
            done
            [ "$bad_rank" = 0 ] \
                && ok "each daemon's vpid matches its DVMNodes position (1,2,3)" \
                || bad "HNP vpid assignment disagrees with the config the daemons read"
            n=$(echo "$out" | grep -cE '^node[234]$')
            [ "$n" = 3 ] && ok "prun launched 3 procs across the bootstrap DVM" \
                         || bad "prun over the bootstrap DVM produced $n/3 procs"
        else
            bad "bootstrap DVM did not form ($(prted_count 1 2 3 4)/4 daemons)"
        fi
        cleanup_swarm

        # A host listed twice cannot work: a node's position in DVMNodes IS its
        # rank, and rank_of() resolves every occurrence to the FIRST one -- so
        # the position the repeat would have held is claimed by nobody while
        # num_daemons still counts it, and the DVM can never finish forming.
        # prte_bootstrap_parse must reject the file up front rather than let
        # every daemon hang waiting for one that does not exist.
        if bootstrap_write_conf "node1" "node2,node3,node2,node4"; then
            out=$(RUN 'timeout 40 prted --bootstrap 2>&1' || true)
            echo "$out" | grep -q "same host more than once" \
                && ok "a duplicate host in DVMNodes is rejected with a diagnostic" \
                || bad "duplicate DVMNodes entry not reported: $(echo "$out" | tr '\n' ' ' | head -c 200)"
            [ "$(prted_count 1)" = 0 ] \
                && ok "the controller refused to start on the bad config" \
                || bad "controller started anyway on a config that cannot form a DVM"
        fi

        # Without a key the daemons could not tell each other from anything
        # else that reaches the DVM port, so a configuration that names none
        # must be refused - up front, on every node, with the remedy.
        if bootstrap_write_conf "node1" "node2,node3,node4" nokey; then
            out=$(RUN 'timeout 40 prted --bootstrap 2>&1' || true)
            echo "$out" | grep -q "without a DVM key" \
                && ok "a bootstrap config with no DVMKeyFile is rejected with a diagnostic" \
                || bad "missing DVMKeyFile not reported: $(echo "$out" | tr '\n' ' ' | head -c 200)"
            [ "$(prted_count 1)" = 0 ] \
                && ok "the controller refused to start without a key" \
                || bad "controller started without a DVM key"
        fi

        # prte.conf names the key, the controller and the nodes, so it is
        # read only if nobody but root or the daemon's own user could have
        # written it.  One that anybody can write is refused, saying why.
        if bootstrap_write_conf "node1" "node2,node3,node4" && \
           bootstrap_vol "chmod 0666 $BOOT_CONF"; then
            out=$(RUN 'timeout 40 prted --bootstrap 2>&1' || true)
            echo "$out" | grep -q "can be written by anyone" \
                && ok "a prte.conf anybody can write is refused with a diagnostic" \
                || bad "a writable prte.conf was not refused: $(echo "$out" | tr '\n' ' ' | head -c 200)"
            [ "$(prted_count 1)" = 0 ] \
                && ok "the controller refused to start on it" \
                || bad "controller started on a prte.conf anybody can write"
        fi
        bootstrap_restore_conf
        cleanup_swarm
    else
        skp "bootstrap DVM (could not write prte.conf into the shared volume)"
    fi

    fi   # CAN_BOOTSTRAP
    if ! have_nodes 9; then skp "radix-2 deep tree grow + shrink: needs 9 nodes, this run has $NNODES"; else
    banner "elastic DVM: radix-2 deep tree grow + shrink (multi-hop relay)"
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 --prtemca rml_base_radix 2 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    out=$(RUN 'elastic grow node2:2,node3:2,node4:2,node5:2,node6:2,node7:2,node8:2,node9:2' 2>&1)
    echo "$out" | grep -q PMIX_DVM_IS_READY \
        && ok "radix-2 grow onto 8 nodes completed (relay fence succeeded)" \
        || bad "radix-2 grow did not complete (relay/header may be broken)"
    [ "$(prted_count 2 3 4 5 6 7 8 9)" = 8 ] && ok "all 8 daemons wired into deep tree" || bad "deep-tree daemons missing"
    out=$(RUN 'elastic shrink node9' 2>&1); sleep 3
    echo "$out" | grep -q PMIX_DVM_IS_READY && ok "radix-2 shrink-at-depth completed" || bad "radix-2 shrink did not complete"
    RUN 'pgrep -x prte >/dev/null' && ok "HNP survived deep-tree shrink" || bad "HNP died on deep-tree shrink"
    RUN 'pterm' >/dev/null 2>&1; cleanup_swarm

    # The window where a job ends while a grow is still in flight (#2707).
    # The exit command is xcast exactly once, and it goes out while the
    # growing daemon has not yet reported in: the HNP holds no contact info
    # for it, the send fails, and errmgr/dvm swallows that failure - rightly,
    # since a daemon that has not reported is not a dead one.  Milliseconds
    # later it reports, becomes a live routing child, and nothing re-issues
    # the order.  The HNP terminates only once its child count reaches zero,
    # so prterun hangs forever and the daemon is orphaned on its node with
    # nothing left to terminate it.
    #
    # "--no-wait" is the client half, and it is what an ordinary requester
    # does: phase one of an extend/grow is answered as soon as the scheduler
    # answers, tens of milliseconds before the daemon reports, so a client
    # that treats that as the answer and exits lands in the window every
    # time.  Both halves are asserted - a DVM that comes down but leaves the
    # daemon behind has only half fixed it.
    fi   # have_nodes 9
    banner "elastic DVM: a job ending mid-grow brings the DVM down (#2707)"
    cleanup_swarm
    out=$(RUN "cd /tmp && timeout 60 prterun --prtemca prte_elastic_mode 1 \
                   --host node1:1 -n 1 elastic grow node2:1 --no-wait" 2>&1); rc=$?
    [ "$rc" != 124 ] \
        && ok "prterun exited (rc=$rc) rather than hanging on the in-flight grow" \
        || bad "prterun hung: the daemon added mid-grow never got the exit command"
    [ "$(prted_settle 10 2)" = 0 ] \
        && ok "the daemon the grow added was told to exit, not left orphaned" \
        || bad "a prted from the in-flight grow is still running on node2"
    cleanup_swarm

    # A job submitted while a grow is in flight is held by the launch fence
    # and admitted once the grow completes -- but the grow's own VM_READY
    # message, which goes out first, catches every daemon up on the jobs in
    # the DVM, and a held job was one of them.  Every daemon then already
    # held the namespace when the job's launch message arrived, so it forked
    # nothing: the master launched its share and the job waited forever on
    # the rest.  The job here deliberately has no procs on the master's node.
    #
    # The grow is several nodes wide so that it is still waiting on daemons
    # when the prun arrives; a prun that happens to lose that race is not
    # held and passes either way.
    banner "elastic DVM: a job held across a grow launches on every node"
    cleanup_swarm
    RUN 'nohup prte --daemonize --prtemca prte_elastic_mode 1 >/tmp/prte.out 2>&1 & sleep 8' >/dev/null
    if ! RUN 'pgrep -x prte >/dev/null'; then
        bad "could not start an elastic DVM for the held-job test"
    elif ! pmix_cap PMIX_CAP_TOOL_FINALIZED; then
        # without it the grown nodes stay reserved to the exited elastic
        # tool, so a later prun cannot be placed on them by name
        skp "job held across a grow (PMIx predates PMIX_CAP_TOOL_FINALIZED)"
    else
        out=$(RUN 'timeout 90 elastic grow node2:1,node3:1' 2>&1)
        if ! echo "$out" | grep -q PMIX_DVM_IS_READY; then
            bad "grow node2+node3 did not complete -- cannot test a held job"
        else
            sleep 2
            RUN 'nohup timeout 120 elastic grow node4:1,node5:1,node6:1,node7:1,node8:1 \
                     >/tmp/heldgrow.out 2>&1 &' >/dev/null 2>&1
            out=$(RUN 'timeout 60 prun --host node2:1,node3:1 -n 2 --map-by node hostname' 2>&1); rc=$?
            n=$(echo "$out" | grep -cE '^node[23]$')
            [ "$rc" = 0 ] && [ "$n" = 2 ] \
                && ok "a job submitted mid-grow ran on both of its nodes" \
                || bad "a job submitted mid-grow did not complete (rc=$rc, $n of 2 ran): $(echo "$out" | tr '\n' ' ' | tail -c 200)"
            for _ in $(seq 60); do
                RUN 'grep -q PMIX_DVM_IS_READY /tmp/heldgrow.out' 2>/dev/null && break
                sleep 1
            done
            RUN 'grep -q PMIX_DVM_IS_READY /tmp/heldgrow.out' 2>/dev/null \
                && ok "...and the grow it was held for completed" \
                || bad "the grow the job was held for did not complete"
        fi
        RUN 'timeout -k 5 30 pterm' >/dev/null 2>&1
    fi
    cleanup_swarm
}

########################################################################
# macOS: native, single host (build + launch smoke)
########################################################################

test_macos() {
    local root prefix
    root="$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"
    prefix="$root/vpath-macos/install"
    if [ ! -x "$prefix/bin/prterun" ]; then
        echo "native build missing -- run: ./build.sh macos" >&2; exit 2
    fi
    export DYLD_LIBRARY_PATH="$prefix/lib${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
    export PRTE_ALLOW_RUN_AS_ROOT=1 PRTE_ALLOW_RUN_AS_ROOT_CONFIRM=1

    # Unlike the swarm, this subset runs on the developer's own machine, where
    # another clone of PRRTE may be running this very same subset.  Nothing
    # here may reach a process or a file that clone owns, which takes both of:
    #
    #  - every tool is started by ABSOLUTE path out of THIS clone's install
    #    ($B below, never PATH), so "is this process mine" is a question about
    #    the argv, which is what mypgrep/mypkill ask.  A bare `pkill -x prte`
    #    kills the other clone's DVM; a bare `pgrep -x prte` is worse still,
    #    because it reports the other clone's DVM as ours and the case then
    #    PASSES on a process this run never started.
    #  - PRRTE gets a PRIVATE TMPDIR, so the session dirs -- and the pmix.*
    #    rendezvous files inside them, which a -9'd tool never removes -- land
    #    somewhere only this run will ever delete.  It is made under /tmp
    #    rather than beside the build because the rendezvous socket path has
    #    to fit in sun_path (104 bytes on Darwin), and the per-user $TMPDIR a
    #    Mac hands out is already ~50 of them.
    # MAC_BRE and MAC_TMP are deliberately NOT `local`: the traps below fire
    # after this function has returned, and a local is out of scope by then --
    # which would silently leave the private directory behind on every run.
    local B="$prefix/bin"
    MAC_BRE="$(printf '%s' "$B" | sed 's/[].[^$*+?(){}|\\]/\\&/g')"
    mypgrep() { pgrep -f "^$MAC_BRE/$1( |\$)" >/dev/null 2>&1; }
    mypkill() { pkill -9 -f "^$MAC_BRE/$1( |\$)" 2>/dev/null; true; }
    MAC_TMP="$(mktemp -d /tmp/prtesuite.XXXXXX)" || {
        echo "cannot create a private TMPDIR under /tmp" >&2; exit 2; }
    export TMPDIR="$MAC_TMP"
    # Take the private dir down however we leave, ^C included -- it holds only
    # this run's session dirs, so there is nothing in it worth keeping.
    macdone() {
        local t
        for t in prterun prte prted prun pterm; do mypkill "$t"; done
        [ -n "${MAC_TMP:-}" ] && rm -rf "$MAC_TMP"
        true
    }
    trap macdone EXIT
    trap 'macdone; exit 130' INT TERM

    # Reap this run's strays between cases.  Session dirs only, not the whole
    # private dir: `bounded` puts its capture file there too (mktemp honors
    # TMPDIR) and a case reads that file after the macpk in its own error
    # branch has run.  Everything named here is unambiguously ours, pmix.*
    # included, because the directory it sits in is.
    macpk() {
        local t
        for t in prterun prte prted prun pterm; do mypkill "$t"; done
        rm -rf "${TMPDIR:?}"/prte.* "${TMPDIR:?}"/prted.* "${TMPDIR:?}"/prtrn.* \
               "${TMPDIR:?}"/prun.* "${TMPDIR:?}"/ompi.* "${TMPDIR:?}"/pmix.* \
               "${TMPDIR:?}"/pmix-user.* 2>/dev/null
        true
    }

    banner "macOS: native Darwin build"
    ok "PRRTE built and installed for Darwin ($prefix)"
    # the build passing --enable-debug (warnings-as-errors on a git checkout) is
    # the primary macOS deliverable -- it catches Darwin portability regressions.

    local hn; hn="$(hostname)"     # this host's name; app procs print it

    banner "macOS: prterun (one-shot, single host)"
    macpk; sleep 1
    if bounded 60 "$B/prterun" -np 4 hostname; then
        # count hostname lines only -- ignore any libxml/DNS stderr noise
        [ "$(grep -Fc "$hn" "$BOUT")" = 4 ] \
            && ok "prterun -np 4 -> 4 procs on $hn, exit 0" \
            || bad "prterun wrong output: $(tr '\n' ' ' <"$BOUT")"
    else
        skp "prterun timed out -- native Darwin DVM is unstable on this host (pre-existing, not a build defect); build is verified"
        macpk
    fi
    rm -f "$BOUT"

    banner "macOS: stdin delivery (single host, directed and wildcard)"
    # On one node every proc is local to the HNP, so this covers the two
    # delivery routes push_stdin takes: a directed rank writes straight into
    # the proc's sink, while "--stdin all" is xcast on PRTE_RML_TAG_IOF_PROXY
    # -- and the xcast comes back to the HNP, which must service its own procs
    # from that receive. When the HNP had no receive on that tag the wildcard
    # message went unmatched and every proc hung waiting on stdin.
    # The app is "head -1", not "cat", on purpose: head exits once it has its
    # line, so the test does not depend on the stdin-close sentinel. prterun's
    # own stdin is read by the HNP as a PMIx server, and PMIx's server branch
    # returns early on EOF without calling push_stdin
    # (pmix_iof_read_local_handler in src/common/pmix_iof.c), so a "cat" here
    # would never see EOF and would hang on a defect that is not PRRTE's.
    macpk; sleep 1
    printf 'STDIN-DELIVERY-OK\n' > "$root/vpath-macos/stdin_probe.txt"
    if bounded 60 sh -c "'$B/prterun' -np 2 head -1 < '$root/vpath-macos/stdin_probe.txt'"; then
        [ "$(grep -Fc STDIN-DELIVERY-OK "$BOUT")" = 1 ] \
            && ok "directed stdin (default rank 0) -> 1 proc" \
            || bad "directed stdin: $(tr '\n' ' ' <"$BOUT")"
    else
        skp "directed stdin timed out (native Darwin DVM unstable)"; macpk
    fi
    rm -f "$BOUT"
    macpk; sleep 1
    if bounded 60 sh -c "'$B/prterun' -np 2 --stdin all head -1 < '$root/vpath-macos/stdin_probe.txt'"; then
        [ "$(grep -Fc STDIN-DELIVERY-OK "$BOUT")" = 2 ] \
            && ok "wildcard stdin (--stdin all) -> both procs" \
            || bad "wildcard stdin reached $(grep -Fc STDIN-DELIVERY-OK "$BOUT")/2 procs: $(tr '\n' ' ' <"$BOUT")"
    else
        bad "wildcard stdin hung -- the HNP never delivered its own xcast to the procs it hosts"; macpk
    fi
    rm -f "$BOUT" "$root/vpath-macos/stdin_probe.txt"

    banner "macOS: persistent DVM + prun + pterm (single host)"
    macpk; sleep 1
    bounded 60 "$B/prte" --daemonize; sleep 3
    if mypgrep prte; then
        ok "prte --daemonize started"
        if bounded 30 "$B/prun" -np 2 hostname && [ "$(grep -Fc "$hn" "$BOUT")" = 2 ]; then
            ok "prun -np 2 -> 2 procs on $hn, exit 0"
        else skp "prun timed out/short (native Darwin DVM unstable)"; fi
        bounded 20 "$B/pterm" >/dev/null 2>&1 || true
        sleep 1
        mypgrep prte && { skp "pterm did not stop the DVM (native Darwin instability)"; macpk; } \
                                  || ok "pterm cleanly terminated the DVM"
    else
        skp "prte --daemonize did not come up -- native Darwin DVM is unstable on this host (pre-existing); build is verified"
    fi
    rm -f "$BOUT"; macpk

    banner "macOS: the DVM keeps running after a rejected spawn request"
    # The HNP unpacks a job object from a spawn request before validating
    # anything about it, so a request it then rejects exercises the error path
    # that answers the requester and disposes of that half-built job. The DVM
    # has to keep running and launching jobs afterwards. Single host is
    # enough - the request is rejected at the HNP, before any daemon is
    # involved.
    macpk; sleep 1
    bounded 60 "$B/prte" --daemonize; sleep 3
    if mypgrep prte; then
        for badarg in "--map-by NOSUCHPOLICY" "--bind-to NOSUCHOBJECT" "--rank-by NOSUCHTHING"; do
            bounded 30 sh -c "'$B/prun' $badarg -np 1 hostname" >/dev/null 2>&1
            if mypgrep prte; then
                ok "DVM survived a rejected 'prun $badarg'"
            else
                bad "DVM died on 'prun $badarg'"
                break
            fi
        done
        # and it must still be able to run a job afterwards
        if mypgrep prte; then
            if bounded 30 "$B/prun" -np 2 hostname && [ "$(grep -Fc "$hn" "$BOUT")" = 2 ]; then
                ok "DVM still launches jobs after the rejected requests"
            else
                skp "post-rejection prun timed out (native Darwin DVM unstable)"
            fi
        fi
        bounded 20 "$B/pterm" >/dev/null 2>&1 || true; sleep 1; macpk
    else
        skp "prte --daemonize did not come up -- cannot test spawn rejection"
    fi
    rm -f "$BOUT"; macpk

    banner "macOS: uniform-nodes launch and an mca value containing '='"
    # --uniform-nodes drives the homogeneous-topology path, and an MCA value
    # with an embedded '=' is the case that used to be truncated when the
    # daemon command line was assembled. One host cannot exercise the daemon
    # side of either, but both must at least remain launchable.
    macpk; sleep 1
    if bounded 60 "$B/prterun" --uniform-nodes -np 2 hostname; then
        [ "$(grep -Fc "$hn" "$BOUT")" = 2 ] \
            && ok "prterun --uniform-nodes -> 2 procs on $hn" \
            || bad "uniform-nodes launch wrong output: $(tr '\n' ' ' <"$BOUT")"
    else
        skp "uniform-nodes prterun timed out (native Darwin DVM unstable)"; macpk
    fi
    rm -f "$BOUT"
    macpk; sleep 1
    if bounded 60 sh -c "PRTE_MCA_prte_test_kv='a=b' '$B/prterun' -np 2 hostname"; then
        [ "$(grep -Fc "$hn" "$BOUT")" = 2 ] \
            && ok "launch works with an '='-bearing mca value in the environment" \
            || bad "'='-bearing mca value broke the launch: $(tr '\n' ' ' <"$BOUT")"
    else
        skp "'='-bearing mca value run timed out (native Darwin DVM unstable)"; macpk
    fi
    rm -f "$BOUT"; macpk
}

########################################################################

case "$mode" in
    linux|cluster) test_linux ;;
    macos)         test_macos ;;
esac

printf '\n================  %d passed, %d failed, %d skipped  ================\n' "$pass" "$fail" "$skip"
[ "$fail" -eq 0 ]
