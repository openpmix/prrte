Overview
========

PRRTE does not itself contain a scheduler. It runs on the nodes a resource
manager such as Slurm allocated to it, or on those named to it by the user,
and supports requests that change what the DVM holds and directives that
operate on the jobs within an allocation, as a means of providing users and
researchers with an environment within which they can investigate/explore
dynamic operations.

A PRRTE v5.0 DVM does not work under an attached PMIx-based scheduler. A
tool that connects declaring itself the DVM's scheduler
(``PMIX_SERVER_SCHEDULER``) is refused with ``PMIX_ERR_NOT_SUPPORTED``, and
a request to define a resource block (``PMIx_Resource_block``) is answered
with the same status.
