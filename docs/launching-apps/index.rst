.. _label-running-applications:

Launching applications
======================

PRRTE can launch processes in a wide variety of environments,
but they can generally be broken down into two categories:

#. Scheduled environments: these are systems where a resource manager
   and/or scheduler are used to control access to the compute nodes.
   Popular resource managers include Slurm, PBS/Pro/Torque, and LSF.
#. Non-scheduled environments: these are systems where resource
   managers are not used.  Launches are typically local (e.g., on a
   single laptop or workstation) or via ``ssh`` (e.g., across a small
   number of nodes).

PRRTE provides two commands for starting applications:

#. ``prun`` - submits the specified application to an existing persistent DVM
   for execution. The DVM continues execution once the application has
   completed. The prun command will remain active until the application
   completes. All application and error output will flow through prun.
   ``prun`` must run on a node where one of the DVM's daemons is
   running: see :ref:`label-prun-local-daemon`.
#. ``prterun`` - starts a DVM instance and submits the specified application
   to it for execution. The DVM is terminated once the application completes.
   All application and error output will flow through prterun.

The rest of this section usually refers only to ``prterun``, even though the
same discussions also apply to ``prun`` because the command line syntax
is identical.

.. note:: "Until the application completes" includes anything the application
          *spawns*. A job started with ``PMIx_Spawn`` (or ``MPI_Comm_spawn``)
          outlives the job that started it by default, and both commands wait
          for the whole spawn tree: output from every job in the tree is
          forwarded, and the exit status reported is the first non-zero status
          returned by any of them |mdash| the primary job or anything
          descended from it. Use the ``report-child-jobs-separately`` runtime
          option (``prterun --help runtime-options``) to have only the primary
          job's status decide the command's exit status, with a spawned job's
          non-zero status reported on its own instead.

          A job a *tool* starts is not in that tree. A ``prun`` run from a
          job script launches a step, not a child of the script: ``prun``
          waits for the step, and the step's output and exit status are
          returned to it, for the script to act on.

.. note:: The processes of a job connect to the DVM either as PMIx clients,
          as MPI programs do, or as PMIx tools, as ``prun`` does. The first
          to connect decides which for the whole job, on every node, until
          the job ends. So once a job script has used ``prun``, start its
          MPI programs with ``prun`` too: one the script runs directly is
          refused, and its ``PMIx_Init`` fails. A job found to have both, on
          different nodes, is ended.

          A connection is also taken only from the process PRRTE started for
          that rank, or from one descended from it, so a wrapper script may
          run the program as its child. A program that something else starts,
          or whose parent has exited, is refused.


.. toctree::
   :maxdepth: 1

   quickstart
   prerequisites
   scheduling

   localhost
   ssh
   slurm
   lsf
   tm
   gridengine

   multi-user
   unusual
   troubleshooting
