.. -*- rst -*-

   Copyright (c) 2026      Nanook Consulting  All rights reserved.

   $COPYRIGHT$

   Additional copyrights may follow

   $HEADER$

.. The following line is included so that Sphinx won't complain
   about this file not being directly included in some toctree

Connect only to a DVM whose daemons run as the given user: a user name
known on this node, or a numeric uid. A value of digits alone is a uid.

Without this option, the tool connects only to a DVM run by its own
user, or by a user the site names in the PMIx MCA parameter
``ptl_base_server_access``, and never to one run by root. A DVM shared
between users usually runs as root (see :ref:`label-multi-user-dvm`),
so reaching one takes ``--dvm-user root`` (or ``--dvm-user 0``). A DVM
run by any user other than the one named is refused. The tool reports
the user the DVM runs as when it refuses it.

The tool must be built against a PMIx that supports this (v7.0 or
later). With an earlier PMIx, the option is refused with an error.
