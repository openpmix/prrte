Usage
=====

Without a resource manager, ``prterun``/``mpirun`` executes the set operations an
application requests itself. Give it enough slots for the processes a grow adds:

.. code-block:: console

   $ mpirun --host n1:8,n2:8,n3:8,n4:8 --map-by slot --bind-to none -np 8 \
         ./DynMPISessions_v2a_release -c 120 -l 32 -m i+ -n 8 -f 10

(from `miniapps <https://gitlab.inria.fr/dynres/applications/miniapps>`_: grow from 8 to 32
processes, 8 at a time).

With `DynRM <https://gitlab.inria.fr/dynres/dyn-procs/dyn_rm>`_, the resource manager starts
the PRRTE DVM(s) itself and connects to them as a PMIx tool; jobs are submitted to DynRM (see
the `DynRM examples <https://gitlab.inria.fr/dynres/applications/dynrm_examples>`_). Useful
MCA parameters for debugging: ``--prtemca state_base_verbose 100``,
``--prtemca pmix_server_verbose 5``.
