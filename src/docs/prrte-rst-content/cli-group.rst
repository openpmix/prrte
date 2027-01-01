.. -*- rst -*-

   Copyright (c) 2027      Nanook Consulting  All rights reserved.

   $COPYRIGHT$

   Additional copyrights may follow

   $HEADER$

.. The following line is included so that Sphinx won't complain
   about this file not being directly included in some toctree

Run the processes of the job under the given group: a group name known on
this node, or a numeric gid. It must be one the job's user belongs to.
Without this option, they run under the group the command itself runs
under, whatever group the DVM was started under |mdash| so a command run
after ``newgrp`` or ``sg`` needs no option. The user's other groups are
unchanged. The group applies to the whole job, and may be given only once.

On a DVM run by an ordinary user, a node that cannot run processes under
another group refuses the job and says what it tried (see
:ref:`label-job-group`).
