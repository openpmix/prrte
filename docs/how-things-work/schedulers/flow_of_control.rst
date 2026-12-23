Flow-of-Control
===============

Describe how allocation requests are flowed to the scheduler,
scheduler attachment upon startup of either side, where response
to allocation requests are returned and how they get back to
the requestor, where session controls are received for allocation
instantiation and how that is done, where session control is
called to indicate all jobs complete in session.

Probably best to start with an overview of how things flow
and then drill down into the respective steps.

Allocation requests have to be serviced by the scheduler. Since
a requestor could attach directly to the scheduler (e.g., in the
case of a tool submitting a session request) or to a daemon within
the RM (who must then relay it to its system controller for forwarding
to the scheduler), the scheduler must inform the RM of the allocation
via the ``PMIx_Session_control`` API - i.e., the RM cannot guarantee
its ability to intercept and process an allocation response to learn
of a session that needs to be instantiated.

A scheduler attaches to the DVM master as a tool that declares itself the
scheduler (``PMIX_SERVER_SCHEDULER``), naming its own namespace and rank.
The master accepts that only from a tool running as root, as the user the
DVM runs as, or as a user named by the ``prte_pmix_scheduler_uids`` MCA
parameter - a comma-separated list of user names or numeric ids, for a
scheduler that runs as a service user of its own. It forgets the scheduler
when it disconnects, after which the DVM answers session and allocation
requests itself again.

The scheduler's namespace has to be one nothing in the DVM already holds,
since a request made in that namespace is taken as the scheduler's. A
scheduler naming a namespace a job or another tool holds is refused with
``PMIX_ERR_EXISTS``, and the DVM reports the namespace, the scheduler's
uid, and the uid and pid of the holder. Names of the form
``<DVM namespace>@N`` are the DVM's own, given to the jobs it launches and
the tools it names: a tool that names itself into that family is taken
only to join a job that already exists, and is otherwise refused with
``PMIX_ERR_EXISTS``.

The same users are the ones the DVM takes as its scheduler when it is the
one connecting - started with ``PMIX_CONNECT_TO_SCHEDULER``, or told of a
scheduler later. Where its PMIx accepts a list of uids in
``PMIX_SERVER_UID``, the DVM passes root, its own user and the
``prte_pmix_scheduler_uids`` users there, and its PMIx connects only to a
server running as one of them. It names the same users when it makes a
scheduler that connected to it the server its requests go to.

PRRTE's role in the ``PMIx_Allocation_request`` flow is generally to
pass the request on to the scheduler, and transport the reply back
to the requestor.

Before passing a request on, or serving it itself, PRRTE checks that it is
well formed. Each directive has to carry the type the PMIx standard gives it
and a value it can take; a job (``PMIX_SESSION_APP``, ``PMIX_SESSION_JOB``)
comes only with the apps of a new allocation; ``PMIX_ALLOC_TIME_LIMIT`` is
for an allocation that exists, and not together with ``PMIX_ALLOC_TIME``; and
a new allocation has to ask for some resource - nodes, a number of nodes or
cpus, cpus, memory, or resource blocks. A request that is not is refused
with ``PMIX_ERR_BAD_PARAM``, and the requester is told which directive was
wrong. Whether what it asks for can be had is for whoever serves it to say.

When PRRTE passes a request on - to the scheduler, or to another DVM's
data server - it passes the requester's ``PMIX_USERID`` and
``PMIX_GRPID`` on as its own PMIx server gave them, with
``PMIX_REQUESTOR``. The receiving PMIx server keeps them when the DVM runs
as root or as that server's own user, and otherwise takes the request as
the DVM's own. A request relayed to PRRTE is judged the same way: by the
identity relayed from a peer of root or of the DVM's user, and as the
peer's own from anyone else.

Every request for new or extended resources (``PMIX_ALLOC_NEW``,
``PMIX_ALLOC_EXTEND``) also says whom the allocation is for, as
``PMIX_ALLOC_UID`` and ``PMIX_ALLOC_GID``. A requester may name its own
user - root may name any user - and any group it belongs to; naming
anything else is refused with ``PMIX_ERR_NO_PERMISSIONS`` before the
request goes anywhere. Where the requester names neither, PRRTE adds its
own user and group. The scheduler is to grant the allocation for exactly
that user and group and return both in its answer; an answer that names
another, or none, is an error, and PRRTE hands what was granted back.
The allocation then belongs to that user and group - they are who may
later extend or release it.

``PMIX_ALLOC_ACTIVATE`` is the exception: PRRTE answers it itself,
without involving any resource manager. It asks for a daemon on nodes
the requestor **already holds** - an allocated node the DVM is not
spanning, because a ``--host``/``--hostfile`` given at startup narrowed
which nodes got one, or because a released reservation handed it back
without one. Nothing is added to the allocation and no slot count
changes, so there is nothing to ask a scheduler for and nothing a
scheduler could refuse; for the same reason the request is served even
where the scheduler owns the allocation, which is where a request for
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

PRRTE only creates a session object as a result of a call from the
scheduler via ``PMIx_Session_control``. That holds for a new allocation
PRRTE passed on, too: the scheduler grants it by instantiating the session
(``PMIX_SESSION_INSTANTIATE``) under its own session id and the
allocation's ``PMIX_ALLOC_ID``, naming the requester in
``PMIX_REQUESTOR``, and answers the request only once PRRTE has done so.
The answer then only tells the requester what was granted. PRRTE finds the
session the answer names, and finishes it from the request - what only the
request says: the namespace that owns it (``PMIX_ALLOC_TARGET``, or the
requester), and what becomes of its nodes when that namespace ends
(``PMIX_ALLOC_INHERITANCE``). The allocation stands on its own: it lasts
until it is released, its time runs out or the scheduler ends it, and the
tool that asked for it may leave as soon as it has its answer. It lasts
only as long as its owner when the request asks for that - by naming
``PMIX_ALLOC_INHERITANCE``, or with ``PMIX_SESSION_SEP`` set to false - and
the allocation a spawn carries lasts as long as the job. A session made to
run apps ends when they do. A request that is not waiting
(``PMIX_ALLOC_NOT_WAITING``) is only acknowledged; its session is the one
the scheduler's directive makes, when it is granted.

PRRTE tells the scheduler which session a requester runs in
(``PMIX_SESSION_ID``) on every request it passes on that does not name one
- on a new allocation, always, in place of any the requester named. That is
where the scheduler finds the resource blocks the requester defined there.
A request for a new allocation that asks for its resources to be put in
the general pool (``PMIX_ALLOC_SHARE``) is not supported under a scheduler
yet, which grants from that pool. What it does with each directive
of that API - and where it deviates from the letter of the attribute
description, as it must for preemption - is documented in
:ref:`Session Control <session-control-label>`.
