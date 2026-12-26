.. -*- rst -*-

   Copyright (c) 2022-2026 Nanook Consulting.  All rights reserved.
   Copyright (c) 2023 Jeffrey M. Squyres.  All rights reserved.

   $COPYRIGHT$

   Additional copyrights may follow

   $HEADER$

.. The following line is included so that Sphinx won't complain
   about this file not being directly included in some toctree

The ``output`` command line directive must be accompanied by a
comma-delimited list of case-insensitive options that control how
output is generated. The full directive need not be provided |mdash| only
enough characters are required to uniquely identify the directive. For
example, ``MERGE`` is sufficient to represent the
``MERGE-STDERR-TO-STDOUT`` directive |mdash| while ``TAG`` can not be
used to represent ``TAG-DETAILED`` (though ``TAG-D`` would suffice).

Supported values include:

* ``TAG`` marks each output line with the ``[job,rank]<stream>:`` of
  the process that generated it

* ``TAG-DETAILED`` marks each output line with a detailed annotation
  containing ``[namespace,rank][hostname:pid]<stream>:`` of the
  process that generated it

* ``TAG-FULLNAME`` marks each output line with the
  ``[namespace,rank]<stream>:`` of the process that generated it

* ``RANK`` marks each output line with the ``[rank]<stream>:`` of the
  process that generated it

* ``TIMESTAMP`` prefixes each output line with a ``[datetime]<stream>:``
  stamp. Note that the timestamp will be the time when the line is
  output by the DVM and not the time when the source output it

* ``XML`` provides all output in a pseudo-XML format

* ``MERGE-STDERR-TO-STDOUT`` merges stderr into stdout

* ``DIR=DIRNAME`` redirects output from application processes into
  ``DIRNAME/<namespace>/rank.<rank>/std[out,err,diag]``. The provided name
  will be converted to an absolute path

* ``FILE=FILENAME`` redirects output from application processes into two
  files per process, ``FILENAME.<namespace>.<rank>.out`` and
  ``FILENAME.<namespace>.<rank>.err``. The rank is zero-padded to the width
  of the job's largest rank. The provided name will be converted to an
  absolute path. To choose the names yourself, see ``PATTERN`` below

Only one of ``DIR`` and ``FILE`` may be given.

The files are written on the node where ``prun`` or ``prterun`` runs,
whichever nodes the processes are on, so the file system does not have to be
shared. ``prun`` has to stay attached to the job for its files to be written.

A job that one of the processes spawns is written there too. If its spawn
request names no files, it has files like those of the job that spawned it,
with its own namespace in their names |mdash| or it shares the same file, if a
``PATTERN`` gives the two the same name. The other choices given to
``--output``, such as ``TAG``, apply to it as well unless its spawn request
says otherwise.

Supported qualifiers include:

* ``COPY`` |mdash| when combined with the ``DIR`` or ``FILE`` option,
  directs that a copy of the output also be sent to the stdout/err
  streams

* ``NOCOPY`` |mdash| when combined with the ``DIR`` or ``FILE`` option,
  do not copy the output to the stdout/err streams (default). ``COPY``
  and ``NOCOPY`` cannot both be given.

* ``RAW`` |mdash| do not buffer the output into complete lines, but
  instead output it as it is received.

* ``PATTERN`` |mdash| when combined with the ``FILE`` option, the given
  name is a pattern you compose yourself rather than a stem to be
  annotated with the namespace and rank. These conversions are expanded
  in it:

  .. list-table::
     :header-rows: 1

     * - Conversion
       - Expands to
     * - ``%n``
       - the job's namespace
     * - ``%r``
       - the process's rank
     * - ``%R``
       - the rank, zero-padded to the width of the job's largest rank
     * - ``%h``
       - the hostname of the node the process ran on
     * - ``%%``
       - a literal ``%`` character

  The stream suffix (``.out`` or ``.err``) is still appended, so stdout
  and stderr can never land on the same file. A pattern containing no
  ``%`` at all is therefore simply a fixed name shared by every process
  in the job.

  For example, ``--output file=run/%h/rank-%R:pattern`` writes each
  process's stdout to ``run/<hostname>/rank-<rank>.out``.

  Any conversion other than those listed above is an error, reported
  when the command line is parsed. ``PATTERN`` given without ``FILE``
  is also an error.

.. note:: Directives and qualifiers are case-insensitive.

Every directive and qualifier above that asks a yes-or-no question
|mdash| everything except ``DIR`` and ``FILE``, which name a place to
write |mdash| may also be given an explicit truth value:

.. code::

   --output tag        the directive is requested
   --output tag=1      the same, said explicitly
   --output tag=0      the directive is NOT requested

True may also be written ``T``, ``Y``, ``TRUE``, ``YES``, ``ON`` or
``ENABLE``, and false ``F``, ``N``, ``FALSE``, ``NO``, ``OFF`` or
``DISABLE`` |mdash|
case-insensitively, and as whole words (``TR`` is not an abbreviation of
``TRUE``).

A value that is neither true nor false is refused rather than guessed at:
the truth test underneath reads anything it does not recognize as
``false``, so ``tag=maybe`` would otherwise quietly turn tagging off.

``--output`` describes the job as a whole: there is no way to give one app
context of an MPMD command line different output handling from another. It
may therefore be written in *any* app context and applies to all of them.
Two app contexts that ask for opposite things are refused, since there is
no way to honor both.
