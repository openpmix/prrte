DynRes PRRTE
============

The DynRes fork of `PRRTE <https://github.com/openpmix/prrte>`_, the PMIx reference runtime,
with runtime support for *Dynamic Processes with PSets* (DPP): it keeps track of process sets,
executes set operations on running jobs (starting processes for a grow, removing them for a
shrink, adding hosts to the DVM), and passes requests to a dynamic resource manager such as
`DynRM <https://gitlab.inria.fr/dynres/dyn-procs/dyn_rm>`_.

For PRRTE itself see the upstream documentation in ``docs/``.

**Source code:** `dynres/dyn-procs/prrte <https://gitlab.inria.fr/dynres/dyn-procs/prrte>`_

.. toctree::
   :maxdepth: 2
   :caption: Contents:

   installation
   interface
   usage
   testing
