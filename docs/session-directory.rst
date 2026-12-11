Session directory
=================

PRRTE establishes a "session directory" on the filesystem to serve as
a top-level location for temporary files used by both the local PRRTE
daemon and its child processes.

This is done to enable quick and easy cleanup in the event that PRRTE
is unable to fully cleanup after itself.

More detail on session directories is provided in the How Things Work
:ref:`session directory <session-dir-detail-label>` section.

Directory location
------------------

PRRTE decides where to locate the root of the session directory by
examining the following (in precedence order):

#. If the value of the ``prte_top_session_dir`` MCA parameter is not
   empty, use that (it defaults to empty).

   .. note:: MCA parameters can be set via environment variables, on
             the command line, or in a parameter file.

   .. note:: If necessary, the value of the top session directory on
             the local node where the launcher (e.g., ``prun``, ``prterun``,
             or ``mpirun``) is executing can be set separately from
             the value to be used on compute nodes via the
             ``prte_local_tmpdir_base`` and ``prte_remote_tmpdir_base``
             parameters.

#. If the environment variable ``TMPDIR`` is not empty, use that.
#. If the environment variable ``TEMP`` is not empty, use that.
#. If the environment variable ``TMP`` is not empty, use that.
#. Use ``/tmp``

Directory name
--------------

The session directory is named

.. code::

   <prefix>.XXXXXX

where `prefix` names the tool setting up the session directory -
`prte`, `prtrn` (for `prterun`), `prted` or `prun`, for example - though
special tools may also create a session directory tree. The six
characters after the prefix are chosen when the directory is created,
so that no two directories have the same name: any number of instances
of a tool can run at once on a node, and on a temporary directory shared
between nodes, each node's instances still have directories of their
own. A directory already in the temporary directory is never used.

Each session directory holds an empty file named after the node it
belongs to:

.. code::

   node.<nodename>

so that a directory found later - left behind on a shared file system,
for example - can be traced to its node. The file is removed with the
directory, and stays while PRRTE keeps anything else there, such as
output files.

.. note::

   Each tool will generate its own session directory tree. This
   is done to avoid cleanup race conditions where one tool might
   cleanup the session directory, and thereby remove the contact
   information for a tool that is continuing to execute.


Tools
-----

The rendezvous files that tell a tool how to reach a daemon are not in
the session directory tree. Every daemon - ``prte`` (or ``prterun``)
and each ``prted`` - is a PMIx server, and PMIx writes its files in the
daemon's temporary directory, in a subdirectory of its user's own named
``pmix-user.<uid>``. A tool such as ``prun`` looks for them under its
own temporary directory. A tool started with a different ``TMPDIR``
than the daemon it is to reach therefore finds nothing, and has to be
pointed at the daemon's rendezvous file (``prun --dvm-uri
file:<path>``). See :ref:`label-prun-local-daemon`.

Within ``pmix-user.<uid>`` the files form a tree, one directory per
host, then one per way of naming a daemon. For a DVM of namespace
``prte-n1-4242@0`` and session rendezvous ID ``7`` (computed by
``prte``, and the same on every node), the daemon on node ``n1`` with
pid ``5150`` writes::

    <tmpdir>/pmix-user.<uid>/
        n1/
            session/7              the DVM's session on this node
            pid/5150               this daemon, by its pid
            ns/prte-n1-4242@0      the DVM's namespace on this node

with each file's lock in a ``.lock`` directory beside it. No file's name
repeats what the directories above it say, so no name is longer than a
host name or a namespace. A ``prte`` started with ``--system-server``
also writes ``pmix.sys.<host>``, which is not part of the tree. The
directories stay when the daemon exits; the files go. The PMIx
documentation (``ptl``, "Rendezvous files") describes the tree in full,
including the extra names written for tools of PMIx releases before
v7.0.

A tool picks a daemon on its node by what it names:

.. list-table::
   :header-rows: 1
   :widths: 45 55

   * - ``prun`` given
     - looks for
   * - nothing
     - ``<host>/session/<id>``: its user's only DVM on the node
       (several are an error, and it must be told which)
   * - ``--namespace <ns>``
     - ``<host>/ns/<ns>``
   * - ``--pid <pid>``
     - ``<host>/pid/<pid>``
   * - ``--dvm-uri <uri>`` or ``--dvm-uri file:<path>``
     - no file in the tree: the daemon the URI names
   * - ``--system-server-only`` / ``--system-server-first``
     - ``pmix.sys.<host>``

On a node with one daemon of the DVM, all of these reach that daemon. A
tool attached to a daemon other than ``prte`` has its requests -
spawning a job, job control - relayed to ``prte`` like any other
request from that daemon.

**A daemon beside prte.** With ``ras_base_launch_orted_on_hn``, a
``prted`` (rank 1) runs on the node running ``prte`` (rank 0) and hosts
every process of the DVM's jobs there, while ``prte`` hosts none. Both
are servers of the DVM's namespace and session, but only one server on
a node can hold the files by namespace and by session. ``prte``
therefore *defers* them to rank 1: it tells PMIx so
(``PMIX_SERVER_RNDZ_DEFER``), and writes only its file by pid, plus
``pmix.sys.<host>`` when it is the system server. Deferring changes
nothing else. Both daemons listen and take tools; what differs is which
one each way of naming a daemon finds on that node:

.. list-table::
   :header-rows: 1
   :widths: 45 55

   * - ``prun`` on that node given
     - reaches
   * - nothing
     - rank 1
   * - ``--namespace`` (the DVM's)
     - rank 1
   * - ``--pid`` of ``prte``
     - ``prte``
   * - ``--pid`` of rank 1
     - rank 1
   * - ``--dvm-uri``
     - whichever daemon the URI names (``prte --report-uri`` reports
       ``prte``'s)
   * - ``--system-server-only`` / ``--system-server-first``
     - ``prte``, when it is the system server

A tool attached to rank 1 works as a tool attached to any other
``prted``: what only ``prte`` can do is relayed to it. Until rank 1 has
started, nothing on that node answers to the DVM's namespace or session;
``prte`` is reached there by its pid or URI throughout. On every other
node nothing changes.

This needs a PMIx that provides ``PMIX_SERVER_RNDZ_DEFER``. With an
older one, ``prte`` holds the names as before, and rank 1 fails to start
on that node, finding them held.
