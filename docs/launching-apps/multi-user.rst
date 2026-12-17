.. _label-multi-user-dvm:

A DVM serves one user
=====================

A PRRTE v5.0 DVM serves one user: the user it runs as. Sharing a DVM
between users is not available in the v5.0 series.

* Tools of any other user, root's included, are refused when they
  connect, at the daemon on every node of the DVM.

* What a DVM connects to is its user's too. ``prun`` and ``pterm``
  connect only to a DVM the operating system reports running as the user
  that runs them, and the DVM attaches only to a scheduler or an external
  data server (``prte_pmix_server_uri``) running as its own
  user. A server of any other user - root's included - or one whose user
  the operating system cannot report is refused, however it was named,
  with ``PMIX_ERR_INVALID_CRED``.

* Every process the DVM starts runs as the DVM's own user, with that
  user's groups. A job belonging to any other user - root's included - is
  refused, with a message saying why, and the tool that asked is told
  ``PMIX_ERR_NO_PERMISSIONS``. A DVM run as root does not take on another
  user for a job, and a job is never run with the DVM's privileges
  instead.

* A session or an allocation is for the DVM's own user. A request that
  names another with ``PMIX_ALLOC_UID`` - including one from root, or
  from a scheduler instantiating a session - is refused with
  ``PMIX_ERR_NO_PERMISSIONS``. A scheduler that instantiates a session must
  still name its owner with ``PMIX_ALLOC_UID`` and ``PMIX_ALLOC_GID``.

* A request is always taken as that of the process that sent it, with the
  user and group the operating system reports for its connection. A
  ``PMIX_ORIGIN_USERID`` or ``PMIX_ORIGIN_GRPID`` naming whom it acts for
  is not taken.

* The DVM keeps no access lists. A spawn, or a ``PMIx_Publish``, that
  gives ``PMIX_ACCESS_PERMISSIONS``, ``PMIX_ACCESS_USERIDS`` or
  ``PMIX_ACCESS_GRPIDS`` is refused with ``PMIX_ERR_NOT_SUPPORTED``.

The files the DVM opens for a job - a hostfile, a hostfile of hosts to
add, a rankfile or sequential-mapping file, and the process table
(``--rtos output-proctable=<file>``) - are opened as the DVM's user, as are
the output files a job's ``--output`` directive names.

The DVM reaches every node as the user it runs as. A host may therefore
not name an account to reach it as - ``user@host``, or ``username=`` in a
hostfile - on the command line, in a hostfile, a rankfile, a hostfile of
hosts to add, or the node list of an allocation or session; such a request
is refused. A host name may contain only letters, digits, ``.``, ``-`` and
``_``.

Allocations and time limits
---------------------------

A user asks for resources - a new allocation, or more nodes or time for one
of its own - with ``PMIx_Allocation_request``, and any scheduler attached
decides. ``PMIx_Session_control`` with ``PMIX_SESSION_INSTANTIATE`` or
``PMIX_SESSION_EXTEND`` is how the scheduler tells the DVM what it has
decided. With no scheduler attached, the DVM's own user's tools may use
them directly.

An allocation request may name a group its requester belongs to with
``PMIX_ALLOC_GID``; any other group is refused with
``PMIX_ERR_NO_PERMISSIONS``.

With no scheduler attached, the DVM applies the time an allocation request
asks for (``PMIX_ALLOC_TIME``): the allocation ends that long after the
request is granted. A later ``PMIX_ALLOC_EXTEND`` naming a time sets a new
limit, that long from then.
