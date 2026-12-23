.. _label-multi-user-dvm:

Sharing a DVM between users
===========================

By default a DVM serves one user: the user it runs as. Tools of any other
user are refused when they connect. The ``prte_pmix_no_foreign_tools``
MCA parameter (default ``true``) controls this; setting it to ``0`` lets
other users' tools connect, to the daemon on any node of the DVM::

   prte --prtemca prte_pmix_no_foreign_tools 0 ...

Each user's tool must also agree to connect to it. A tool connects only
to a DVM run by its own user, or by a user the site names in PMIx's
``ptl_base_server_access`` parameter, and never to one run by root,
unless it is told to. A user tells ``prun``, ``pterm`` and ``prterun
--dvm`` with ``--dvm-user``, naming the user the DVM runs as::

   prun --dvm-user root -n 4 ./a.out

Without it, a tool that reaches a DVM run by root refuses it, and says
that the server runs as uid 0. A program that is itself a PMIx tool
asks the same thing by giving ``PMIX_SERVER_UID`` to
``PMIx_tool_init``. A site whose shared DVM always runs as root can
instead name root for all its users, with ``users=root`` in
``ptl_base_server_access``, so that no one has to ask.

What a tool of another user may then do - signal a job, read its output,
query it - is decided by the job's owner and its access list (see the
``users=`` and ``groups=`` runtime options, ``prterun --help
runtime-options``). The same decides which process sets and PMIx groups a
query tells it of: those with a member in a job the user may access. It is
told all the members of such a set or group. Asking for the members of any
other gets ``PMIX_ERR_NO_PERMISSIONS``. To define or delete a process set, the
user must be allowed to access the jobs of all its members (see
:doc:`/how-things-work/process-groups`).

Who a job's processes run as
----------------------------

A job belongs to the user whose tool started it, and its processes run as
that user, with that user's groups:

* **A DVM running as root** starts every job's processes as the user the
  job belongs to, on every node. They see themselves as that user, their
  PMIx server accepts them as that user, and the session directories made
  for the job (``PMIX_NSDIR``, ``PMIX_PROCDIR``) belong to that user and
  no one else. Jobs of root itself run as root.

* **A DVM running as any other user** cannot start processes as another
  user, so it runs only its own user's jobs and root's. A job of any other
  user is refused, with a message saying why, and the tool that asked is
  told ``PMIX_ERR_NO_PERMISSIONS``. It is never run with the DVM's
  privileges instead.

  A tool also refuses, on its own side, to connect to a server another
  ordinary user runs, unless it is told it may (PMIx's
  ``pmix_ptl_base_server_access``).

So a DVM meant to run several users' jobs runs as root.

Resource limits a job runs under
--------------------------------

A job's processes start with the resource limits of the daemon that
starts them - on a DVM run by root, root's - and not the limits their user
would have at a login: the DVM opens no login session for the user, so
``limits.conf`` and ``pam_limits`` never apply.

``prun`` sends its own limits with the job it asks for, as
``PMIX_SPAWN_RLIMITS``, and every daemon lowers the job's processes to
them where they are lower than its own. A job started by ``prun``
therefore runs under the lower of ``prun``'s limits and the daemon's, for
each resource, and never above either: run ``prun`` with the limits the
job is to have - ``ulimit -c 0``, say - and the job has them, up to what
the daemon has. A program that is itself a PMIx tool gets the same by
giving ``PMIX_SPAWN_RLIMITS`` to ``PMIx_Spawn``. A job started without it
- one that a job's own process spawns, for instance - runs under the
daemon's limits.

The ``prte_set_max_sys_limits`` MCA parameter raises the daemon's own
limits before each launch, and so the most any job it starts may have.
A job from ``prun`` is still held to ``prun``'s limits within that.

Nothing here applies limits the job's user is configured to have and the
requester did not send. A site that needs per-user limits enforced on a
shared DVM imposes them outside it, through the resource manager or the
control groups the job runs in.

On macOS, a daemon cannot change the stack-size limit of the processes
it starts: the system refuses it in a process forked from a thread other
than the main one, as a daemon's are. The other limits are lowered as
described.

Files the DVM opens for a job
-----------------------------

Some directives ask the DVM itself, rather than the job's processes, to
open a file:

* a hostfile, or a hostfile of hosts to add to the DVM;
* a rankfile or sequential-mapping file;
* a file for the process table (``--rtos output-proctable=<file>``).

The DVM opens each of these as the job's own user, with that user's
groups, so a job may name only files its user could open itself. A file
it may not read is reported as one that cannot be opened, and a process
table is created, or replaced, only where the job's user may write. An
allocation request that names a hostfile has it read as the requester in
the same way. Output files a job's ``--output`` directive names are
opened as the job's own user too.

Preloading binaries or files (``--preload-files``, ``--preload-binary``)
is the exception: the DVM reads them, and its daemons write the copies on
every node, as the user the DVM runs as. Preloading is therefore accepted
only from root and from the DVM's own user, and a job of any other user
that asks for it is refused, naming the directive.

Who may grow the DVM
--------------------

Bringing hosts into an elastic DVM - with ``--add-host``,
``--add-hostfile`` or ``--activate`` on a job, or with an allocation
request (``PMIx_Allocation_request``) that names nodes or a hostfile -
changes what the DVM consists of. It is accepted from root, the DVM's own user, and the users
and groups the DVM was started with (``prte --rtos users=...,groups=...``),
as creating a session is. When the DVM hands such requests to a PMIx
scheduler, the scheduler decides instead.

A user asks for resources - a new allocation, or more nodes or time for one
of its own - with ``PMIx_Allocation_request``, and the scheduler decides.
``PMIx_Session_control`` with ``PMIX_SESSION_INSTANTIATE`` or
``PMIX_SESSION_EXTEND`` is not such a request: it is how the scheduler tells
the DVM what it has decided. With no scheduler attached, those two
directives are accepted only from the same users who may grow the DVM, and
that includes the user the session is for. The user a session is for may
still pause, resume, signal and terminate it.

The DVM reaches every node as the user it runs as, and does not start a
daemon as any other user. A host may therefore not name an account to
reach it as - ``user@host``, or ``username=`` in a hostfile - on the
command line, in a hostfile, a rankfile, a hostfile of hosts to add, or
the node list of an allocation or session; such a request is refused,
whoever makes it. A host name may contain only letters, digits, ``.``,
``-`` and ``_``.

Who may add processes to a job
------------------------------

``PMIx_Spawn`` with ``PMIX_SPAWN_ADD_TO_NSPACE`` adds processes to a job
that is running instead of starting a new one. The request need not come
from the job itself: a tool started by the job's owner - a workflow
manager, or a controller resizing an elastic application - may add
processes to the job just as ``prun`` asks for a job to be started. The
request is accepted from:

* a process of the job itself;
* any process or tool running as the user the job belongs to; and
* root and the DVM's own user, as for the DVM's other privileged
  requests.

Anyone else is refused with ``PMIX_ERR_NO_PERMISSIONS``, and the job is
left as it was. A tool of another user can make the request
at all only where the DVM accepts other users' tools (see above).

The job must be an application job whose processes have all been started
and that has not begun to terminate; otherwise the request is refused with
``PMIX_ERR_NOT_FOUND``. The added processes join the job's session and are
placed, ranked and bound as the job's own were, unless the request gives
directives of its own (``PMIX_MAPBY``, ``PMIX_RANKBY``, ``PMIX_BINDTO``,
``PMIX_PPR``), which apply to the added processes only. ``PMIx_Spawn``
returns the job's own namespace once all of them are running.

Whom an allocation is for
-------------------------

An allocation request (``PMIx_Allocation_request``) for new or extended
resources is for the user who makes it, and that user's group, unless it
says otherwise with ``PMIX_ALLOC_UID`` and ``PMIX_ALLOC_GID``. A user may
name only itself; root may name any user. Any user may name a group it
belongs to. Anything else is refused with ``PMIX_ERR_NO_PERMISSIONS``.
The allocation belongs to the user it is for, who may use, extend or
release it. Members of its group may use it - run jobs in it, and see it
in a query - but only when the request named the group with
``PMIX_ALLOC_GID``: a group filled in from the requester's own is recorded
and passed to any scheduler, and grants its members nothing. A user who
wants to share an allocation with a group names it. Extending, releasing,
cancelling or ending the allocation stays with the user it is for, root
and the user the DVM runs as.

With no scheduler attached, the DVM applies the time an allocation request
asks for (``PMIX_ALLOC_TIME``): the allocation ends that long after the
request is granted. A later ``PMIX_ALLOC_EXTEND`` naming a time sets a new
limit, that long from then. The user an allocation is for may change a limit
it set itself; a limit set by root, the DVM's own user, a user named by
``prte --rtos users=...,groups=...``, or a scheduler may be changed only by
one of them, and an attempt by the allocation's user is refused with
``PMIX_ERR_NO_PERMISSIONS``.
