#!/usr/bin/env python3
#
# Copyright (c) 2026      Nanook Consulting  All rights reserved.
# $COPYRIGHT$
#
# Additional copyrights may follow
#
# $HEADER$
#
# A tool does not run if one of our MCA parameters was given a value it
# cannot have.
#
# The value was reported when the parameter was registered, but then the
# default was used and the tool went on, so a job ran with a setting its user
# had not asked for.  Each case gives one bad value to a tool of this build
# tree and expects it to name the parameter and fail.  prte must not bring up
# a DVM (prterun is an installed link to it, so the build tree has none), and
# prun and pterm must stop before they look for one: there is none here, so
# that alone would fail them.

import os
import subprocess
import sys

TOOLS = os.environ.get("PRTE_BUILT_TOOLS")
LIMIT = 30  # seconds: a DVM that does come up stays

DVM = ["--allow-run-as-root"]
NO_DVM = ["--dvm-uri", "file:/nonexistent/check_bad_setting"]

# what is run, its arguments, the parameter, its value, and what may not be
# in the output
CASES = [
    # one of the parameters every tool registers
    ("prte/prte", DVM, "prte_max_recon_attempts", "abc", "DVM ready"),
    ("prte/prte", DVM, "prte_keep_fqdn_hostnames", "", "DVM ready"),
    # one that a framework registers when the HNP opens it
    ("prte/prte", DVM, "iof_base_output_limit", "12x", "DVM ready"),
    ("prun/prte-submit", NO_DVM + ["-n", "1", "hostname"], "prte_max_recon_attempts", "abc",
     "nonexistent"),
    ("prte_info/prte-info", ["--path", "bindir"], "prte_max_recon_attempts", "abc", "Bindir"),
    ("pterm/prte-term", NO_DVM, "prte_max_recon_attempts", "abc", "nonexistent"),
]


def run(tool, args, extra):
    env = dict(os.environ)
    # prte takes an application unless it was run as "prte".  Where the linker
    # writes an RPATH, as on RHEL, libtool runs the uninstalled one as
    # "lt-prte", which then stops for want of an application before the HNP
    # has opened its frameworks.  So say what it was run as.
    env["PRTE_BASENAME"] = "prte"
    env.update(extra)
    try:
        out = subprocess.run([os.path.join(TOOLS, tool)] + args, env=env, timeout=LIMIT,
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
    except subprocess.TimeoutExpired as err:
        return None, (err.stdout or b"").decode(errors="replace")
    return out.returncode, out.stdout.decode(errors="replace")


def main():
    if TOOLS is None:
        print("SKIP: PRTE_BUILT_TOOLS does not say where the built tools are")
        return 77
    nfail = 0
    for tool, args, name, value, never in CASES:
        rc, out = run(tool, args, {"PRTE_MCA_" + name: value})
        ok = rc not in (None, 0) and name in out and never not in out
        print('%s: %s with %s="%s" does not run' % ("PASS" if ok else "FAIL",
                                                    os.path.basename(tool), name, value))
        if not ok:
            nfail += 1
            print("  exit status %s, output:\n%s" % (rc, out))
    return 1 if nfail else 0


if __name__ == "__main__":
    sys.exit(main())
