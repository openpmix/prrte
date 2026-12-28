.. _session-control-label:

Session Control
===============

A *session* in PRRTE is an allocation: a named set of nodes, together with
the jobs running on them. The ``PMIx_Session_control`` API is how a
tool creates, operates on, and reclaims one. This section describes
what PRRTE does with each directive of that API, and — where PRRTE cannot
do exactly what the directive describes — what it does instead and why.

Allocation requests and session control
---------------------------------------

Two PMIx APIs touch sessions, and they do different jobs:

* ``PMIx_Allocation_request`` is how a user *asks* for resources to be
  assigned to it: a new allocation, or more nodes or more time for one it
  already holds (``PMIX_ALLOC_EXTEND``). The resource manager decides, or the
  DVM where there is none.

* ``PMIx_Session_control`` issues directives to a session. Its
  ``PMIX_SESSION_INSTANTIATE`` and ``PMIX_SESSION_EXTEND`` directives are not
  requests for resources: they tell the DVM what to do - start a session over
  these nodes, or give this session more nodes or more time.

Both produce the same PRRTE object, a session; they differ in who may ask.

Who answers a request
---------------------

A session control request can reach PRRTE from a tool or from an application
process, and it can arrive at any daemon in the DVM. The DVM master is the
authority over the DVM's sessions, and executes it. A request arriving at any
other daemon is relayed to the master, which applies the same rules it would
to a request that arrived directly, so a caller gets the same answer whichever
daemon it happens to be attached to.

The requestor must be entitled to act on the session. A v5.0 DVM serves one
user (see :doc:`/launching-apps/multi-user`), and a session may be created or
extended by that user's tools. A user can also ask for more for its own
session with ``PMIx_Allocation_request``. Ownership is by user, not by
namespace, so a second command run by the same person reaches an allocation
their first command created, even though the tool namespace of the first
command is long gone.

Operations
----------

The operational directives are alternatives, not a program: naming more than
one in a single request is refused with ``PMIX_ERR_BAD_PARAM``. A session id
of ``UINT32_MAX`` applies the operation to every session the requestor
controls (never to the DVM's own unreserved node pool).

Instantiation
^^^^^^^^^^^^^

``PMIX_SESSION_INSTANTIATE`` creates the session named by the request's
session id. The resources it is to hold are named by ``PMIX_SESSION_RESOURCES``
(an array that may carry ``PMIX_ALLOC_NODE_LIST``, ``PMIX_ALLOC_ID``,
``PMIX_ALLOC_REQ_ID``, ``PMIX_ALLOC_TIME`` and ``PMIX_ALLOC_INHERITANCE``), or
by those same keys given directly on the request. ``PMIX_ALLOC_ID`` is
required: it is the id the requester assigns to the allocation, and the one
the session is named by in allocation requests from then on. An
instantiation without one is refused with ``PMIX_ERR_BAD_PARAM``, and one
whose id already names a session with ``PMIX_ERR_EXISTS``. Those nodes join the DVM's
node pool and are then withheld from general use: a job may map onto them only
if it is running in this session. A node the DVM already holds keeps the
number of slots it has, whatever number the node list gives.

``PMIX_SESSION_APP`` supplies the applications to start once the session
exists, and ``PMIX_SESSION_JOB`` the job-level directives that go with them
(job info without apps is an error, as is either one outside an
instantiation). The job is launched into the new session. If the DVM had to
be extended across newly-named nodes, the job waits until those daemons are
up before it is mapped.

The answer carries ``PMIX_SESSION_ID``, the session's ``PMIX_ALLOC_ID``, and — when apps were given — the ``PMIX_NSPACE`` of the launched job.
For a request that named apps, the answer is deferred until the launch
completes, so a successful return means the job is running.

Two constraints are worth knowing:

* **A session must be given resources if it is given apps.** A session
  withholds the nodes named for it, so one created with no resource
  description holds nothing and no job in it can be mapped. PRRTE refuses
  such a request up front rather than letting it appear to succeed and then
  fail in the mapper with "no nodes are available".

* **An instantiation that names no apps is a standing reservation.** It
  persists until it is explicitly terminated (or its time limit expires). One
  that *does* name apps exists in order to run them, and is reclaimed when the
  last of them retires — at which point its nodes return to the general pool.

* **A node belongs to one session at a time.** A request naming a node that
  another session holds is refused; the node becomes available again when
  that session ends or releases it.

* **Only an elastic DVM grows.** A node that is not yet part of the DVM can be
  given to a session only if the DVM was started with
  ``--prtemca prte_elastic_mode 1``. Otherwise the request is refused, and
  nodes the DVM already runs on can still be reserved.

Pause and resume
^^^^^^^^^^^^^^^^

``PMIX_SESSION_PAUSE`` stops every process of every job in the session with
``SIGSTOP``; ``PMIX_SESSION_RESUME`` continues them with ``SIGCONT``. PRRTE
tracks which jobs it has stopped, so a resume does not signal a job that was
never paused and a pause does not re-signal one that already is.

Note what this does **not** do: the processes keep their memory and their
slots. PRRTE has no checkpoint facility with which to vacate a paused job and
reinstate it later.

Preempt and restore
^^^^^^^^^^^^^^^^^^^

``PMIX_SESSION_PREEMPT`` and ``PMIX_SESSION_RESTORE`` are the same mechanism
applied to selected jobs: the jobs named by ``PMIX_NSPACE`` qualifiers, or all
of them if none is given.

**PRRTE's preemption is suspension-based, and this is a deliberate
deviation.** The attribute describes preemption as halting the jobs *and
recovering their resources*. Recovering them would mean checkpointing the
jobs out of memory and restoring them later; PRRTE has no such facility, and
terminating them instead would make the paired ``PMIX_SESSION_RESTORE``
impossible to honor at all. So a preempted job stops and holds its
resources, and a restored job resumes exactly where it was. A caller that
genuinely needs the nodes back should terminate the session.

Signal
^^^^^^

``PMIX_SESSION_SIGNAL`` delivers the given signal to every process of every
job in the session, or to the jobs named by ``PMIX_NSPACE`` qualifiers.

Terminate
^^^^^^^^^

``PMIX_SESSION_TERMINATE`` kills every job in the session. A job that was
paused is continued first, since a stopped process cannot act on a
termination order. The session itself is reclaimed once the last job has
retired, so that its nodes are not pulled out from under processes still
being killed.

Extend
^^^^^^

``PMIX_SESSION_EXTEND`` adds nodes to a session (``PMIX_ALLOC_NODE_LIST``,
which also extends the DVM across them), revises its time limit
(``PMIX_ALLOC_TIME`` or ``PMIX_TIMEOUT``), or revises what becomes of its
nodes at the end (``PMIX_ALLOC_INHERITANCE``). An extend that extends nothing
is an error. Like instantiation, it is accepted only from those who may
create a session. A host given as
``user@host``, here or on instantiation, names an account to reach it as,
which is refused from anyone: the DVM reaches every node as its own user.

Separation
^^^^^^^^^^

``PMIX_SESSION_SEP`` detaches a session from the namespace that owns it, so
that the two terminate independently. It may accompany any other operation, or
stand alone to change the disposition of an existing session.

**A session created through this API is detached by default**, which is the
opposite of an allocation reservation and is deliberate. A reservation is
nodes a tool took for its own use, and it dies with that tool. A session is
named, addressable by anyone authorized, and destroyed by an explicit
terminate, by its own time limit, or — when it was created to run apps — when
those apps finish. Tying it to the requester instead would make the API
unusable for the thing it exists to do: the requester is a tool, its namespace
lasts only as long as the request, and the session would be reclaimed out from
under its own jobs the moment the caller disconnected. Giving
``PMIX_SESSION_SEP`` a **false** value on the instantiation opts back into
requester lifetime.

Completion
^^^^^^^^^^

``PMIX_SESSION_COMPLETE`` is something a runtime reports, not something it is
told: PRRTE is the only party that knows when the jobs have finished and the
nodes are free. A request carrying it is refused with
``PMIX_ERR_NOT_SUPPORTED``.

Session lifetime
----------------

A time limit may be imposed on a session with ``PMIX_ALLOC_TIME`` or
``PMIX_ALLOC_TIME_LIMIT`` (in ``months:days:hours:minutes:seconds``, scanned
from the right, so a bare ``"2"`` is two seconds) or ``PMIX_TIMEOUT`` (in
seconds) on the instantiation. ``PMIX_ALLOC_TIME_LIMIT`` given together with
either of the others is refused.
When the limit expires PRRTE terminates the session exactly as an explicit
``PMIX_SESSION_TERMINATE`` would. ``PMIX_SESSION_EXTEND`` adds to what is
left of the limit. No limit is in force unless one was asked for.

With no resource manager, an allocation request (``PMIx_Allocation_request``)
may ask for a time limit with ``PMIX_ALLOC_TIME`` as well, on
``PMIX_ALLOC_NEW`` or ``PMIX_ALLOC_EXTEND``, and the DVM applies it the same
way.

When a session is reclaimed, ``PMIX_ALLOC_INHERITANCE`` decides what becomes
of its nodes: ``PMIX_ALLOC_INHERIT_NONE`` and ``PMIX_ALLOC_INHERIT_CHILD``
hand them back to the resource manager, and the default returns them to the DVM's
general pool. Handing the nodes away is the destructive choice, so it is the
one a caller has to ask for rather than the one it gets by saying nothing.
The DVM master's own node is never shrunk out of its own DVM, even when it is
a member of the reservation being handed back.

Handing nodes back shrinks the DVM, so it needs a resource manager to hand them to
and a DVM that can change size (``prte_elastic_mode``). Without either, the
nodes go back to the DVM's general pool instead, daemons and all, whatever
the disposition says. The same holds for a release of a reservation, by
allocation id or by naming its nodes: with no resource manager the nodes
return to the general pool. Taking a node out of a DVM that has none is a release of a node of the general pool, which only those who
may change the DVM may ask for.

What PRRTE does not support
---------------------------

* **Provisioning.** ``PMIX_SESSION_PROVISION_NODES`` and
  ``PMIX_SESSION_PROVISION_IMAGE`` are refused with
  ``PMIX_ERR_NOT_SUPPORTED``. PRRTE runs on the machines it is given, in the
  state it finds them.

* **Resource selection.** A resource description that asks PRRTE to *choose*
  machines — a node count, a cpu count, a memory size, a queue — is refused.
  Naming the nodes is the caller's job. Node lists (plain, regex, or regex2) are what PRRTE acts on.

* **Creating a session for someone else.** A session belongs to the user and
  group PMIx identified for the request that created it, and they are who may
  later act on it. A request that names an owner, with ``PMIX_ALLOC_UID`` or
  ``PMIX_ALLOC_GID``, is refused with ``PMIX_ERR_NO_PERMISSIONS``. The
  applications a session is created to run (``PMIX_SESSION_APP``) run as the
  user the DVM runs as.

An unrecognized directive is not an error. A request may be addressed at more
than one kind of RTE, and refusing on a key PRRTE simply has no opinion about
would break a caller it otherwise serves.

Trying it out
-------------

``examples/sessionctrl.c`` is a tool that drives each of these operations
against a running DVM. It works against an ordinary ``prte --daemonize``::

    prte --daemonize
    ./sessionctrl instantiate 42 --hosts $(hostname -s) -- /bin/sleep 300
    ./sessionctrl pause 42
    ./sessionctrl resume 42
    ./sessionctrl signal 42 15
    ./sessionctrl terminate 42
    pterm
