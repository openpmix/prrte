Interface
=========

PRRTE adds no new user API; it implements the server side of the DPP extensions of
`DynRes OpenPMIx <https://gitlab.inria.fr/dynres/dyn-procs/openpmix>`_:

Set operation server (``src/runtime/prte_setop_server.c``)
   Receives ``PMIx_Allocation_request(PMIX_ALLOC_SETOP, …)`` from applications
   (``src/prted/pmix/pmix_server_allocate.c``). If a resource manager is connected as a
   PMIx tool, the request is forwarded to it and PRRTE executes the operation the resource
   manager returns; otherwise PRRTE applies it directly (e.g. a grow with
   ``mpi_num_procs_add`` on free slots of the DVM). Requests that depend on a pending
   operation are delayed; ``MPI_PSETOP_CANCEL`` withdraws a pending request.
Executing operations
   Grow/add: launch the new processes into the existing job (sparse ranks after earlier
   shrinks are supported) and, for operations with new hosts, add them to the DVM first.
   Shrink/sub: terminate the removed processes. Then define the output PSets, publish their
   membership and info (``PMIX_PSET_INFO``, ``PMIX_PSET_MEMBERSHIPS``) and notify the
   members.
Queries
   ``PMIX_QUERY_PSETOP_TYPE/INPUT/OUTPUT``, ``PMIX_QUERY_LAUNCH_PSET``,
   ``PMIX_QUERY_PSET_SOURCE_OP`` are answered by the server.
Fault tolerance
   With the ``ft`` changes, processes that fail during an operation are recorded and the
   operation is resolved according to its FT policy instead of hanging.

Every job is a PSet ``mpi://WORLD`` (and ``mpi://SELF``) for its processes; PRRTE names new
PSets ``prrte://base_name/<n>``.
