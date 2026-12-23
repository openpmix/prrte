Registering jobs with the PMIx server
=====================================

Every PRRTE daemon, and the DVM master, hosts a PMIx server for the
processes it starts. A process can find out about its job only what its
daemon has told that server, so the daemon *registers* each job and each
of its local processes before starting them, revises the job when it
changes, and takes it out again when the job ends. This page describes
what PRRTE tells its server, when, and why.

The PMIx side of each call is described in
``PMIx_server_register_nspace(3)``, ``PMIx_server_register_client(3)``
and ``PMIx_server_deregister_client(3)`` in the PMIx documentation.


Registering a job
-----------------

``prte_pmix_server_register_nspace()`` (in
``src/prted/pmix/pmix_server_register_fns.c``) builds the whole job-level
description: the node and process maps, the job and universe sizes, each
app, each local process's ranks, binding and locality, and the job's
owner and access list. It registers every local process with
``PMIx_server_register_client()`` first, then hands the description to
``PMIx_server_register_nspace()`` with the job's number of processes on
this node (``num_local_procs``).

Every daemon receives a job's launch message and registers the job
whether or not it hosts any of its processes, so any server can answer a
question about any job in the DVM. The registration normally happens as
the launch message is processed (``start_registration()`` in
``odls_base_default_fns.c``). It is also made:

* for a job that is mapped but not launched (``PRTE_JOB_DO_NOT_LAUNCH``),
  so it can be queried;
* for the jobs the DVM master tells each daemon about when the DVM comes
  up (``nidmap.c``);
* when a local client asks for data about a job its daemon has not
  registered yet (the wildcard arm of the direct-modex path in
  ``pmix_server_fence.c``).


The job's session
-----------------

Every job runs in a session, and PMIx needs to be told which one with
``PMIX_SESSION_ID`` when the job is registered: PMIx cannot work it out,
and the PMIx Standard (v4.0 on) requires it. The session decides where the
job's session-level values go. ``PMIX_UNIV_SIZE``, which PRRTE gives as
the number of slots in the job's allocation, is one of them. With a
session named, those values belong to the session, and a later revision
reaches every job in it. Without one, PMIx keeps them as the job's own
and refuses an update that changes them.

Only the DVM master knows a job's session (``jdata->session``). So
``prte_set_job_session()``, which binds a job to a session, also records
the session's id in the job's ``PRTE_JOB_SESSION_ID`` attribute. That is
a global attribute, so it travels with the job to every daemon, and the
registration passes it on as ``PMIX_SESSION_ID``. A job bound to no
session is not given that attribute. That means every path that creates
a job has to bind it to a session, the default session (``0``) included:
the DVM's own job and a spawned job both are, and binding to another
session replaces the id, while unbinding removes it.


Revising a job: connect
-----------------------

The only revision PRRTE makes to a registered job is the data a
``PMIx_Connect`` exchanges. When the connect collects data, the
collective delivers each participant's endpoint entries
(``PMIX_PROC_INFO_ARRAY``) and job-level entries
(``PMIX_JOB_INFO_ARRAY``), and ``connect_release()`` in
``pmix_server_dyn.c`` registers each one with its local server as an
update to the namespace it names. That is why every daemon registers
every job: the update needs the namespace to be known already.

The update is marked with ``PMIX_NSPACE_UPDATE`` when the PMIx that PRRTE
was built against defines ``PMIX_CAP_NSPACE_UPDATE`` (configure then sets
``PRTE_PMIX_NSPACE_UPDATE``). Without it, PMIx recognizes an update only
by a negative number of local processes, which is now deprecated.

Either way the count is negative (``-1``). With the attribute, a count of
zero or more is the job's new number of processes on this node, for an
update that moves processes onto the node or off it. A connect moves
none, and ``0`` would tell PMIx that the job's processes not yet
registered on the node are no longer coming. A negative count leaves the
number as it is.


Ending and restarting a process
-------------------------------

When a local process terminates, its daemon deregisters it
(``PMIx_server_deregister_client()``, from ``state_prted.c``, or
``state_base_fns.c`` for a process the DVM master hosts). PMIx then takes
it out of its job's count of local processes, and out of every
collective that was still waiting for it, so a fence that the survivors
reach does not wait for it.

A process PRRTE restarts is restarted in place, under its old rank, on
the same node. ``prte_odls_base_default_restart_proc()``:

* takes the rank back off the departed set the fences consult
  (``prte_grpcomm_proc_restarted()``), before anything the new process
  contributes can be sent;
* registers the rank again with ``PMIx_server_register_client()``. That
  counts it back into its job on the server, so collectives started from
  then on wait for it. A rank the server still holds is updated, and
  that is not treated as a failure.

The maps do not change for a restart in place, so no update of the job is
needed. PRRTE does not move a process to another node, and a spawn
creates a new job rather than adding processes to a running one. Either
would need an update giving the job's new maps, and its new number of
processes on each node affected.


Ending a job
------------

When a job completes, its namespace is deregistered on every daemon
(``PMIx_server_deregister_nspace()``: from the job-cleanup command the
DVM master sends, in ``prted_comm.c``, and from ``state_dvm.c`` on the DVM
master itself). The server then discards everything it held for the job, and
takes the job's processes out of the process sets it keeps.

A daemon does not deregister the namespace when its own processes of the
job have ended, since the job may still be running on other nodes. Until
the DVM master says that the job is over, processes on any node can still
ask for the data of those that ran there.
