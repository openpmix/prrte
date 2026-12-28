.. _man1-prun:

prun
====

.. include_body

prun |mdash| submit a job to a running PRRTE DVM

SYNOPSIS
--------

Single Process Multiple Data (SPMD) model:

.. code:: sh

   prun [options] <program> [<args>]

Multiple Instruction Multiple Data (MIMD) model:

.. code:: sh

   prun [global options] [local options1] <program1> [<args1>] : \
        [local options2] <program2> [<args2>] : ... : \
        [local optionsN] <programN> [<argsN>]

DESCRIPTION
-----------

``prun`` submits a job to an existing instance of the PMIx Reference
Runtime Environment (PRRTE) distributed virtual machine (DVM) |mdash|
one started by :ref:`prte(1) <man1-prte>` |mdash| and waits for it to
complete. Use :ref:`prterun(1) <man1-prterun>` instead to start a DVM,
run a single job in it, and shut it down again.

``prun`` connects, as a PMIx tool, to the DVM daemon on the node where
it runs |mdash| the DVM controller on the node where ``prte`` was
started, or the :ref:`prted(1) <man1-prted>` daemon on any other node of
the DVM |mdash| and that daemon passes the job to the controller. The job
runs across the whole DVM whichever daemon ``prun`` reached.

**The connection is local to the node.** ``prun`` does not reach a DVM
over the network, so it must run on a node where one of the DVM's
daemons is running. To use a DVM from a machine outside it, such as a
login node, log in to one of the DVM's nodes and run ``prun`` there.
``prun`` finds the daemon through the rendezvous files the daemon wrote
in its temporary directory (``$TMPDIR``, else ``/tmp``), so it must run
with the ``TMPDIR`` that daemon was started with, or be given the
daemon's rendezvous file with ``--dvm-uri file:<path>``. When it finds no
daemon, ``prun`` exits reporting that it failed to initialize, "likely
due to no DVM being available". See :ref:`label-prun-local-daemon` for
details.

The connection options below select which of this node's daemons
``prun`` connects to. ``prun`` connects only to a daemon run by its own
user, or by a user the site allows, unless ``--dvm-user`` names the
user the DVM runs as: a DVM run by root, as one shared between users
usually is, is reached only with ``--dvm-user root``.

``prun`` sends its own resource limits (those ``ulimit -a`` shows) with
the job, and the job's processes run under the lower of those and the
daemons' own, for each resource: run ``prun`` with the limits the job is
to have. See :ref:`label-multi-user-dvm` for what this means on a DVM
shared between users.

Each application context on the command line is separated by a ``:``.
The options that precede a context's program apply to that context.
Those that describe the job as a whole, such as ``--timeout``,
``--stdin`` and ``--output``, apply to all of it whichever context they
are written in, and may not be given different values in two of them.
Options are recognized only *before* the program name: the first token
that is not an option is taken as the executable, and everything after
it is passed to the program as its arguments. See "Per-app-context
mapping" under ``--mapby`` for how placement options given on
different contexts combine.

.. caution::

   The MCA parameter options - ``--mca``, ``--prtemca``, ``--pmixmca``
   and ``--tune`` - are the exception: ``prun`` applies them before it
   parses the rest of the command line, so it looks for them across the
   whole line, the program's arguments included. If you are passing MCA
   parameters to your program, put ``--`` in front of the program so
   that ``prun`` stops there:

   .. code:: sh

      prun -n 4 -- ./myapp --mca foo bar

All of the text below is also available from the command itself:
``prun --help`` lists the options, and ``prun --help <option>`` (for
example, ``prun --help mapby``) prints the full description of one.
``prun --help placement`` describes the mapping, ranking and binding
procedure in detail.

DIRECTIVES AND QUALIFIERS
-------------------------

.. include:: /prrte-rst-content/detail-directive-syntax.rst

OPTIONS
-------

A value may follow its option either as the next argument or after an
``=`` (``--np 4`` or ``--np=4``).

.. rubric:: General options

``-h`` | ``--help [<option>]``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Print the list of options, or the full help for the named option.

``-v`` | ``--verbose``
^^^^^^^^^^^^^^^^^^^^^^

Enable typical debug options.

``-V`` | ``--version``
^^^^^^^^^^^^^^^^^^^^^^

Print version and exit.

.. rubric:: Connection options

``--dvm-uri <uri>``
^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-dvm-uri.rst

``--dvm-user <user>``
^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-dvm-user.rst

``--namespace <name>``
^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-namespace.rst

``--pid <pid>``
^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-pid.rst

``--system-server-first``
^^^^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-system-server-first.rst

``--system-server-only``
^^^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-system-server-only.rst

``--wait-to-connect <seconds>``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-wait-to-connect.rst

``--num-connect-retries <num>``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-num-connect-retries.rst

``--do-not-connect``
^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-do-not-connect.rst

``--report-pid <arg>``
^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-report-pid.rst

``--report-uri <arg>``
^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-report-uri.rst

``--allow-run-as-root``
^^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-allow-run-as-root.rst

``--forward-signals <signals>``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-forward-signals.rst

.. rubric:: MCA parameters

MCA parameters given to ``prun`` |mdash| by ``--prtemca``,
``--pmixmca`` or ``--tune`` |mdash| configure the ``prun`` process
itself. The DVM's daemons keep the parameters the DVM was started with;
give those to :ref:`prte(1) <man1-prte>`.

``--prtemca <key> <value>``
^^^^^^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-prtemca.rst

``--pmixmca <key> <value>``
^^^^^^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-pmixmca.rst

``--tune <files>``
^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-tune.rst

.. include:: /man/man1/job-options.rstxt

.. rubric:: Fault tolerance options

``--enable-recovery``
^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-enable-recovery.rst

``--max-restarts <num>``
^^^^^^^^^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-max-restarts.rst

``--continuous``
^^^^^^^^^^^^^^^^

.. include:: /prrte-rst-content/cli-continuous.rst

DEPRECATED COMMAND LINE OPTIONS
-------------------------------

.. include:: /man/man1/deprecated-job-options.rstxt

``--disable-recovery``
   Replaced by ``--rtos recoverable=false``.

``-p`` | ``--parsable`` | ``--parseable``
   Replaced by the ``parseable`` qualifier to ``--display``, e.g.
   ``--display map:parseable``.

ENVIRONMENT
-----------

``MPIEXEC_TIMEOUT``
   The job timeout in seconds, used when ``--timeout`` is not given.

``PRTE_ALLOW_RUN_AS_ROOT``, ``PRTE_ALLOW_RUN_AS_ROOT_CONFIRM``
   When *both* are set to ``1``, permit execution as root |mdash| see
   ``--allow-run-as-root``.

``PRTE_MCA_<name>``, ``PMIX_MCA_<name>``
   Set the PRRTE or PMIx MCA parameter ``<name>``, as ``--prtemca`` and
   ``--pmixmca`` do on the command line.

EXIT STATUS
-----------

``prun`` reports the outcome of the job it launched:

* **0** if the job completed successfully.

* **the application's exit status**, if a process of the job exited with
  a non-zero status or was killed. As with any launcher, only the low
  eight bits survive, and a job of many processes has only one status to
  report: it is the one recorded for the first process whose failure
  caused the job to be terminated, which is also the process named in the
  error message.

* **a non-zero status derived from the reason the job ended**, when the
  job failed without any process having produced an exit status of its
  own |mdash| a job that could not be mapped or launched, for instance.
  Do not attach meaning to the particular value beyond "not zero".

A job belongs to the DVM, not to the ``prun`` that started it. If
``prun`` itself is ended by a signal, its job goes on running: the DVM
does not end a job because the tool that asked for it has gone. To end
such a job, signal its processes, or shut down the DVM with
:ref:`pterm(1) <man1-pterm>`.

Note that ``prun`` reports the *job's* status, not its own: a failure to
reach the DVM, or an invalid command line, also exits non-zero.

EXAMPLES
--------

Start a DVM, run a job of four processes in it, and shut it down:

.. code:: sh

   shell$ prte --daemonize
   shell$ prun -n 4 hostname
   shell$ pterm

Run two application contexts in one job, placing the first by core and
the second by node:

.. code:: sh

   shell$ prun --mapby core -n 4 ./app1 : --mapby node -n 2 ./app2

Show where the processes of a job would be placed, without launching
it:

.. code:: sh

   shell$ prun --rtos donotlaunch --display map -n 16 ./a.out

On the node where ``prte`` runs, connect to the DVM whose controller
wrote its URI to a file. The URI names a socket on that node, so it is
no use on any other:

.. code:: sh

   shell$ prte --report-uri dvm.uri --daemonize
   shell$ prun --dvm-uri file:dvm.uri -n 4 ./a.out

From a login node outside the DVM, run a job in it by logging in to one
of the DVM's nodes:

.. code:: sh

   login$ ssh node2 prun -n 4 ./a.out

.. seealso::
   :ref:`prte(1) <man1-prte>`,
   :ref:`prterun(1) <man1-prterun>`,
   :ref:`pterm(1) <man1-pterm>`,
   :ref:`prte_info(1) <man1-prte_info>`
