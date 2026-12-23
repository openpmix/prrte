Naming process groups and process sets
======================================

The ID of a PMIx process group and the name of a process set are both shared by
the whole DVM. This page says what that means for each.


Process groups
--------------

A program that calls ``PMIx_Group_construct`` gives the new group an ID, a
string of its own choosing.  PRRTE recognizes a group by that ID alone, so
**an ID must be unique across the whole DVM**: it is shared by every job
running there, whichever user each belongs to.


When an ID is in use
--------------------

An ID is in use when it is either

* the ID of a group that has been constructed and not yet destructed, while
  the job of at least one of its members is still running; or
* the namespace of a job the DVM knows.

``PMIx_Group_destruct`` frees the ID.  So does the end of all the members'
jobs, so a program that never destructs its group can be run again on the
same DVM.


What a collision returns
------------------------

* A construct whose ID is in use fails with ``PMIX_ERR_EXISTS``, for every
  process taking part in it.  The group that holds the ID is not affected.
* Two constructs under way at the same time with one ID and different members
  can both fail, with ``PMIX_ERR_BAD_PARAM``.  Which error is seen, and
  whether one of the two succeeds, depends on how they overlap.

In either case the construct can be tried again with another ID, or with the
same one once it is free.


Choosing an ID
--------------

An ID fixed in the program, such as ``my-solver``, works until two copies of
that program run on one DVM at the same time.  Include something that differs
between jobs.  The namespace of a job does, and PMIx gives every process its
own in ``PMIx_Init``:

.. code-block:: c

   char grpid[PMIX_MAX_NSLEN + 1];

   snprintf(grpid, sizeof(grpid), "my-solver:%s", myproc.nspace);
   rc = PMIx_Group_construct(grpid, procs, nprocs, NULL, 0, &results, &nresults);

Every member must give the same ID.  Where the members come from more than one
job, use a namespace they all agree on, such as that of the first process in
the list of members.  A job that has several groups at once needs a different
ID for each.

Jobs started by separate ``prterun`` commands each have a DVM of their own, and
their IDs cannot collide.


Process sets
------------

A process set is a name for a list of processes.  It can be given in two ways:

* **When a job is started.**  The ``--pset <name>`` option of ``prun`` and
  ``prterun``, and the ``PMIX_PSET_NAME`` attribute given to ``PMIx_Spawn``,
  name the processes of an application context as a process set.
* **While the DVM runs.**  A program calls ``PMIx_Job_control`` with the
  ``PMIX_JOB_CTRL_DEFINE_PSET`` attribute, or a user runs PMIx's ``pctrl``
  with its ``--pset`` option.  The targets of the request are the members, and
  may be of several jobs.  Whoever asks must be allowed to access all of those
  jobs, or gets ``PMIX_ERR_NO_PERMISSIONS``.

The name must be unique in the DVM too, whichever way it is given.  It is in
use when it is

* the name of a process set of another job, from when that job is accepted until
  it has ended or the set is deleted;
* the name of a process set defined while the DVM runs, until the jobs of all
  its members have ended or the set is deleted; or
* the namespace of a job the DVM knows.

A job that gives a name in use, or gives one name to two of its application
contexts, is refused, and its ``PMIx_Spawn`` returns ``PMIX_ERR_EXISTS``.  So
does a ``PMIx_Job_control`` that defines a set with a name in use; the set that
has the name is not affected.

A process set and a process group may have the same name: the two are not
related.


Deleting a process set
----------------------

``PMIx_Job_control`` with the ``PMIX_JOB_CTRL_DELETE_PSET`` attribute, or
``pctrl --delete-pset <name>``, deletes a process set and frees its name.  The
processes that were its members are not affected.

Any process set can be deleted, including one named when its job was started,
and by anyone who may access the jobs of all its members, whoever defined it.
Anyone else gets ``PMIX_ERR_NO_PERMISSIONS``.  A name no process set has gets
``PMIX_ERR_NOT_FOUND``.

A set named with ``--pset`` or ``PMIX_PSET_NAME`` is no longer reported once it
is deleted, but the name its application context was started with is: a process
that asks for its own ``PMIX_PSET_NAME`` is still given it.


Changing the members of a process set
-------------------------------------

The members of a set are fixed.  To change them, delete the set and define it
again:

.. code-block:: c

   pmix_info_t dir;

   PMIX_INFO_LOAD(&dir, PMIX_JOB_CTRL_DELETE_PSET, "ocean", PMIX_STRING);
   rc = PMIx_Job_control(NULL, 0, &dir, 1, NULL, NULL);
   PMIX_INFO_DESTRUCT(&dir);

   PMIX_INFO_LOAD(&dir, PMIX_JOB_CTRL_DEFINE_PSET, "ocean", PMIX_STRING);
   rc = PMIx_Job_control(members, nmembers, &dir, 1, NULL, NULL);
   PMIX_INFO_DESTRUCT(&dir);

Each call returns once every daemon of the DVM has been told.  So when the
second one returns, any process that asks, on any node, is given the new
members.

Between the two calls the name is free.  If something else takes it then, the
second call returns ``PMIX_ERR_EXISTS``.
