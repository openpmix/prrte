Flow-of-Control
===============

An allocation request (``PMIx_Allocation_request``) can be made by a tool or
by an application process, and can arrive at any daemon in the DVM. A daemon
other than the DVM master relays it to the master, which returns the answer
by the same path.

Before anything else, the master checks that the request is well formed.
Each directive has to carry the type the PMIx standard gives it
and a value it can take; a job (``PMIX_SESSION_APP``, ``PMIX_SESSION_JOB``)
comes only with the apps of a new allocation; ``PMIX_ALLOC_TIME_LIMIT`` is
for an allocation that exists, and not together with ``PMIX_ALLOC_TIME``; and
a new allocation has to ask for some resource - nodes, a number of nodes or
cpus, cpus, memory, or resource blocks. A request that is not is refused
with ``PMIX_ERR_BAD_PARAM``, and the requester is told which directive was
wrong. Whether what it asks for can be had is for whoever serves it to say.

The master hands the request to the ``ras`` component that provided the
DVM's own allocation. Under a resource manager PRRTE can ask for more - Slurm
is the one supported - that component passes the request to it. With no
resource manager, the DVM serves the request itself.

Every request for new or extended resources (``PMIX_ALLOC_NEW``,
``PMIX_ALLOC_EXTEND``) also says whom the allocation is for, as
``PMIX_ALLOC_UID`` and ``PMIX_ALLOC_GID``. A requester may name its own
user, which must be the user the DVM runs as, and any group it belongs to;
naming anything else is refused with ``PMIX_ERR_NO_PERMISSIONS`` before
the request goes anywhere. Where the requester names neither, PRRTE adds its
own user and group. The allocation then belongs to that user and group.

``PMIX_ALLOC_ACTIVATE`` never involves a resource manager: PRRTE answers it
itself. It asks for a daemon on nodes
the requestor **already holds** - an allocated node the DVM is not
spanning, because a ``--host``/``--hostfile`` given at startup narrowed
which nodes got one, or because a released reservation handed it back
without one. Nothing is added to the allocation and no slot count
changes, so there is nothing to ask a resource manager for and nothing it
could refuse; for the same reason the request is served even where a
resource manager owns the allocation, which is where a request for
new resources cannot be. The nodes are named with ``PMIX_HOST`` and/or
``PMIX_HOSTFILE``, in the same syntax the ``--activate`` command line
option takes, and the request is answered when it is granted - the
daemons themselves are reported by the ``PMIX_DVM_IS_READY`` event that
completes any DVM size change.

Under Slurm, a client's ``PMIX_ALLOC_EXTEND`` is answered once queued,
with ``PMIX_OPERATION_IN_PROGRESS`` and the ``PMIX_ALLOC_ID``.
``PMIX_DVM_IS_READY`` or ``PMIX_ERR_DVM_MOD`` reports the grant. Until
then ``PMIX_ALLOC_REQ_CANCEL`` cancels it; after it, the cancel is
answered ``PMIX_ERR_EXISTS`` with the ``PMIX_ALLOC_ID``, and the
allocation must be released. That ``PMIX_DVM_IS_READY``, and
``PMIX_QUERY_ALLOC_PROPERTIES``, carry ``PMIX_ALLOC_GRANT_TIME``: when
the DVM learned it was granted. ``PMIX_ALLOC_SUBMIT_TIME`` comes with it:
when the DVM master received the request, on the same clock, so a
requester on another host can use the difference between the two.

An allocation request can also arrive **on a spawn**, as
``PMIX_SPAWN_ALLOC``: the value is an array of ``pmix_info_t`` holding the
request's directive (``PMIX_ALLOC_REQ_DIRECTIVE``) and the info a standalone
request would have carried. PRRTE serves that request first, exactly as it
would serve the standalone one, and only launches the job once it is granted
- pointing the job at what it was given, so it maps onto those resources
rather than onto everything else. The two failures are kept apart: an
allocation that is refused fails the spawn with ``PMIX_ERR_JOB_ALLOC_FAILED``
and launches nothing, while a spawn that fails *after* the grant hands the
allocation back before returning its own error. The request is made in the
name of whoever asked for the spawn, but the allocation is the job's: it
lasts as long as the job, and ends with it. A tool that spawns a job and
leaves while it runs leaves the job its allocation, and a process whose
spawned job finishes first does not keep that job's resources held. This
holds for a new allocation; one that extends an existing allocation, or
names its owner with ``PMIX_ALLOC_TARGET``, keeps that owner. This saves a caller the
"request, wait, read the id, spawn into it" sequence, and closes the window
in that sequence where resources are held for a job that does not exist.

PRRTE creates a session object for each allocation it is granted, and for
each session it is directed to instantiate with ``PMIx_Session_control``.
What it does with each directive of that API - and where it deviates from
the letter of the attribute description, as it must for preemption - is
documented in :ref:`Session Control <session-control-label>`.
