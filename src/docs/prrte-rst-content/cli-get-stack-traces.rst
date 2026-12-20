.. -*- rst -*-

   Copyright (c) 2026      Nanook Consulting  All rights reserved.

   $COPYRIGHT$

   Additional copyrights may follow

   $HEADER$

.. The following line is included so that Sphinx won't complain
   about this file not being directly included in some toctree

Get stack traces of all application processes still executing upon
timeout.

Each daemon runs ``gstack``, found on its own ``PATH``, against its
local processes in turn. The traces are printed once every daemon has
sent them, and the job is then terminated. A daemon sends what it has
collected after three quarters of ``prte_timeout_for_stack_trace``
(default 30 seconds), so that it arrives before the DVM controller stops
waiting: a ``gstack`` still running then is stopped, and a process it
did not reach is listed with a line saying so.
