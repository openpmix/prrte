Installation
============

Installing with DynPkgs
-----------------------

`DynPkgs <https://gitlab.inria.fr/dynres/dyn-procs/dyn_procs_setup>`_ installs the DynRes
OpenPMIx, PRRTE and Open MPI together, e.g. with the core environment:

.. code-block:: console

   mpiuser@n1:~$ dynpkgs env_install dpp_core
   mpiuser@n1:~$ source /opt/hpc/build/dynpkgs/backend/install/dynpkgs/envs.sh dpp_core --load --export

or only this package: ``dynpkgs pkg_install prrte``. The build runs in
``/opt/hpc/build/prrte`` and installs to ``/opt/hpc/install/prrte``. ``--sanitize``
(package ``prrte_asan``) builds with AddressSanitizer, ``--enable-debug`` a debug build,
``--version=<tag>`` the commits of a published version manifest.

Manual installation
-------------------

Build OpenPMIx, then PRRTE, then Open MPI, all from the DynRes repositories (branch
``main``). Requirements: autotools, flex, a C compiler (and Fortran for Open MPI), hwloc
and libevent development packages.

.. code-block:: console

   $ git clone --recursive https://gitlab.inria.fr/dynres/dyn-procs/prrte.git
   $ cd prrte
   $ ./autogen.pl
   $ ./configure --prefix=$HOME/opt/prrte --with-pmix=$HOME/opt/pmix \
         --disable-werror --with-hwloc=/usr --with-libevent=/usr
   $ make -j && make install

Put ``$HOME/opt/prrte/bin`` on ``PATH`` and ``$HOME/opt/prrte/lib`` on
``LD_LIBRARY_PATH``, on every node (PRRTE starts its daemons over ssh).
