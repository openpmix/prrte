.. _label-multi-user-dvm:

A DVM serves one user
=====================

A PRRTE v5.0 DVM serves one user: the user it runs as. Sharing a DVM
between users is not available in the v5.0 series.

* Tools of any other user, root's included, are refused when they
  connect, at the daemon on every node of the DVM.

* What a DVM connects to is its user's too. ``prun`` and ``pterm``
  connect only to a DVM the operating system reports running as the user
  that runs them, and the DVM attaches only to an external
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
  names another with ``PMIX_ALLOC_UID`` - including one from root - is
  refused with ``PMIX_ERR_NO_PERMISSIONS``.

* A request is taken as that of the user and group PMIx gives for it: those
  the operating system reports for the connection of the process that made
  it.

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

.. _label-job-group:

The group a job runs under
--------------------------

Many sites account for work by group, and a user who works on several
projects changes group from one job to the next. A job's processes run
under the group its requester was using - the group ``prun`` runs under,
or for a job that another job's process spawns, that job's group - and not
the one the DVM was started under. One DVM therefore serves them all::

   prte --daemonize
   prun -n 4 ./a.out                 # under the login group
   sg projectb -c "prun -n 4 ./a.out"
   prun --group projectb -n 4 ./a.out

The last two are the same. ``--group`` takes a name or a numeric gid, and
``prterun`` accepts it too; a program gives ``PMIX_REQUESTED_GRPID`` to
``PMIx_Spawn``, with the directives for the whole job: one given for a
single application is refused. A job may be run only under a group its
user belongs to, and is refused otherwise. Only the process's group
changes: the user's other groups are as they were.

A DVM running as root changes group as it starts each process. A DVM
running as an ordinary user has no right to, even for that user's own
groups, so each of its daemons does what ``newgrp`` and ``sg`` do: it
starts the process through a program that carries the group and is marked
to take it on ("set-group-ID"). The daemon makes its own, by copying
``prte_run_group`` from the PRRTE installation, once for each group. It
looks for somewhere that works, in this order:

#. the DVM's session directory;
#. the job's working directory;
#. the user's home directory;
#. the system's ``sg`` command.

It checks each before it starts any of the job's processes, and if none
works the job is refused, with a message saying what was tried and why each
failed. It is never run under another group instead.

On Linux, the copy is deleted as soon as it has been opened, and run from
there, so nothing stays in any of those directories - except that on NFS
the client keeps a hidden ``.nfs`` file until the DVM ends. macOS cannot
run a deleted file, so there the copy stays in the session directory until
the DVM ends, the other two directories are not used, and there is no
``sg``. On a system with no ``/proc``, other than macOS, only ``sg`` can be
used.

A filesystem mounted with the ``nosuid`` option ignores the mark, as many
sites have ``/tmp`` do. When that is so of all three directories and there
is no ``sg``, place the session directory on a filesystem that is not,
with the ``prte_tmpdir_base`` MCA parameter. Nothing works where gaining
privileges is forbidden altogether, as some containers do: start a DVM
under each group instead.

With ``sg``, some systems keep ``sg`` running as the parent of each
process. Stopping a job's processes as they are executed
(``--stop-on-exec``) does not work there, and the job is refused.

Files the DVM itself writes for a job, such as those named by
``--output``, belong to the group the DVM runs under when the DVM's user
is an ordinary one.

Allocations and time limits
---------------------------

A user asks for resources - a new allocation, or more nodes or time for one
of its own - with ``PMIx_Allocation_request``. The DVM's own user's tools may
also direct the DVM to create or extend a session, with
``PMIx_Session_control`` and ``PMIX_SESSION_INSTANTIATE`` or
``PMIX_SESSION_EXTEND``.

An allocation request may name a group its requester belongs to with
``PMIX_ALLOC_GID``; any other group is refused with
``PMIX_ERR_NO_PERMISSIONS``.

With no resource manager, the DVM applies the time an allocation request
asks for (``PMIX_ALLOC_TIME``): the allocation ends that long after the
request is granted. A later ``PMIX_ALLOC_EXTEND`` naming a time adds it to
what is left of the limit, and leaves an allocation with no limit without
one. To set a new limit, counted from then, name it with
``PMIX_ALLOC_TIME_LIMIT`` instead.
