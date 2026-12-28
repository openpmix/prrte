.. -*- rst -*-

   Copyright (c) 2022-2026 Nanook Consulting  All rights reserved.
   Copyright (c) 2023 Jeffrey M. Squyres.  All rights reserved.

   $COPYRIGHT$

   Additional copyrights may follow

   $HEADER$

.. The following line is included so that Sphinx won't complain
   about this file not being directly included in some toctree

.. note:: PRRTE accepts both the new ``--mapby`` and the older
          deprecated ``--map-by`` cmd line options. For simplicity, the
          following description will refer to the new ``--mapby`` form.

Processes are mapped based on one of the following directives as
applied at the job level:

* ``SLOT`` assigns procs to each node up to the number of available
  slots on that node before moving to the next node in the
  allocation

* ``HWTHREAD`` assigns a proc to each hardware thread on a node in a
  round-robin manner up to the number of available slots on that
  node before moving to the next node in the allocation

* ``CORE`` (default) assigns a proc to each core on a node in a
  round-robin manner up to the number of available slots on that
  node before moving to the next node in the allocation

* ``L1CACHE`` assigns a proc to each L1 cache on a node in a
  round-robin manner up to the number of available slots on that
  node before moving to the next node in the allocation

* ``L2CACHE`` assigns a proc to each L2 cache on a node in a
  round-robin manner up to the number of available slots on that
  node before moving to the next node in the allocation

* ``L3CACHE`` assigns a proc to each L3 cache on a node in a
  round-robin manner up to the number of available slots on that
  node before moving to the next node in the allocation

* ``NUMA`` assigns a proc to each NUMA region on a node in a
  round-robin manner up to the number of available slots on that
  node before moving to the next node in the allocation

* ``PACKAGE`` assigns a proc to each package on a node in a
  round-robin manner up to the number of available slots on that
  node before moving to the next node in the allocation

* ``NODE`` assigns processes in a round-robin fashion to all nodes
  in the allocation, with the number assigned to each node capped
  by the number of available slots on that node

* ``SEQ`` (often accompanied by the file=<path> qualifier) assigns
  one process to each node specified in the file. The sequential
  file is to contain an entry for each desired process, one per
  line of the file.
  A spawned job cannot inherit this directive (see ``INHERIT`` below).

* ``PPR:N``:resource maps N procs to each instance of the specified
  resource type in the allocation. The resource may be an hwloc object
  (``ppr:2:package``) or a class of device (``ppr:2:device=gpu``), which
  places N procs on each such device

* ``RANKFILE`` (often accompanied by the file=<path> qualifier) assigns
  one process to the node/resource specified in each entry of the
  file, one per line of the file.
  A spawned job cannot inherit this directive (see ``INHERIT`` below).

* ``PE-LIST=a,b`` assigns procs to each node in the allocation based on
  the ORDERED qualifier. The list is comprised of comma-delimited
  ranges of CPUs to use for this job. If the ORDERED qualifier is not
  provided, then each node will be assigned procs up to the number of
  available slots, capped by the total number of specified processes
  and the availability of the specified CPUs (i.e., the number of procs
  cannot exceed the number of specified CPUs), with each proc bound to
  all the specified CPUs. If ORDERED is given, then one proc will be
  assigned to each of the specified CPUs, if available, capped by the
  number of slots on each node and the total number of specified
  processes. Providing the OVERLOAD qualifier to the ``--bindto``
  option removes the check on availability of the CPU in both cases.
  A spawned job cannot inherit this directive (see ``INHERIT`` below).

* ``DEVICE=<class|name>`` assigns one proc to each device in the node's
  topology, in PCI bus order, placing it on the CPUs local to that
  device. The value is either a class of device -- ``gpu``, ``network``,
  or ``block`` -- or the name or UUID of one particular device such as
  ``mlx5_0``, in which case every proc is placed near that one device.
  ``nic``, ``fabric`` and ``openfabrics`` are accepted as spellings of
  ``network`` and mean exactly the same set: one entry per card, whether
  the node presents it as an OpenFabrics device (``mlx5_0``), a network
  interface (``ib0``), or both.

  Note there is no bare ``--mapby gpu``: the class is the *value* of the
  ``device`` directive, which is what allows other classes of device to
  be supported later without adding a directive for each.

  A device is assigned to a process rather than subdivided between them,
  so each device takes one process and asking for more processes than
  there are devices is an error unless ``SHARED`` is given.

  Binding descends from the device's *locality*: the nearest object in
  the topology that both contains the device and has CPUs. Asking to
  bind to an object larger than that locality is an error rather than a
  silent widening, since such a binding is not "near the device" at all.
  Whether a given ``--bindto`` is legal therefore depends on the machine,
  not on the command line alone. Where every device on a node is equally
  close to every CPU, the job runs and each proc is still assigned its
  own device, but a warning reports that the binding could not be made
  any more specific.

  To use device locality for CPU binding and let the application select
  its own devices, use ``--bindto core:cpu-only``. This skips the device
  assignment described below and needs only the devices' locations.

  Assigning a **GPU** additionally requires that the GPUs can be named
  to the vendor's runtime. hwloc records a GPU's vendor identity -- an
  NVIDIA ``GPU-<uuid>`` and its AMD and Intel equivalents -- only when it
  is built with that vendor's backend (NVML, RSMI, or Level Zero). Built
  without them, hwloc still reports the GPUs and PRRTE can still place
  processes next to them, but no process can be told which GPU it got in
  terms the library it links will accept. PRRTE refuses the request in
  that case rather than mapping and saying nothing, because the two are
  indistinguishable while the job runs: the placement looks correct and
  the only symptom is that every process on the node ends up using the
  same GPU.

  The hwloc that decides this is the one **PRRTE was built against**,
  since each daemon discovers its own node -- not whatever hwloc happens
  to be installed alongside it. The other device classes are unaffected:
  a network or fabric device is named by its own GUIDs or MAC address,
  which hwloc always has.

  **NVIDIA GPUs do not need NVML.** The NVIDIA kernel driver publishes
  each GPU's ``GPU-<uuid>`` itself, in
  ``/proc/driver/nvidia/gpus/<PCI bus id>/information``. When a daemon
  discovers its node and hwloc has recorded no identity for an NVIDIA
  GPU, the identity is read from that file instead -- it is the same
  value NVML reports -- so mapping by GPU works with a distribution's
  hwloc. A GPU the driver does not list (the driver is not loaded, or a
  container hides it) or lists before the GPU has been initialized (the
  driver then prints the identity as ``?`` characters) is still unnamed,
  and the request is still refused. Starting ``nvidia-persistenced`` keeps
  the GPUs initialized. A node described by ``hwloc_use_topo_file`` is
  never given an identity this way, since the file may describe some
  other machine.

  Because a GPU's identity can now depend on the driver's state when the
  daemon starts, ``--uniform-nodes`` deserves care with GPU mapping. That
  option makes every node take the topology of the first daemon to report,
  so the check is made against that node alone. A different node whose
  driver cannot name one of its GPUs is mapped anyway, and its processes
  are told nothing, so each sees every GPU on its node. Without
  ``--uniform-nodes`` that node is refused.

  Given that identity, each process is also handed its GPUs in the
  variable its vendor's runtime reads -- ``CUDA_VISIBLE_DEVICES`` for
  NVIDIA, ``ROCR_VISIBLE_DEVICES`` for AMD -- naming them by the vendor's
  own identifier. Only processes actually mapped against a device get
  this, and a variable already set in the environment is replaced, since
  ``--mapby device=`` is the more specific request. PRRTE never sets the
  vendor's device *ordering* variable (``CUDA_DEVICE_ORDER`` and its
  equivalents): the identifiers do not depend on the ordering, which is
  the reason for using them, and changing it would renumber devices for
  the rest of the process's life.

  Intel is the exception to "named by identity rather than by index".
  ``ZE_AFFINITY_MASK`` has no identifier form -- it takes Level Zero
  device ordinals -- but the ordinals are not guessed: hwloc's Level Zero
  backend records the driver and device index ``zeDeviceGet`` returned for
  each device, so the value is *read* from that enumeration rather than
  predicted, on the node that will run the process. Because a Level Zero
  driver reads ``ZE_FLAT_DEVICE_HIERARCHY`` first and interprets the mask
  against the devices that model exposes -- the same ordinals name a card
  under ``COMPOSITE`` and a tile under ``FLAT`` -- the model is stated
  alongside the mask whenever the process's environment does not already
  name one. If it names one and it disagrees, nothing is set and a message
  says so: overriding a deliberate choice would change how many devices
  the program sees, and writing a mask that will be read under a different
  model would silently hand it half the hardware it was assigned.

  A process mapped against a **network** device is handed it the same
  way, in the variables the fabric libraries read: ``NCCL_IB_HCA`` and
  ``UCX_NET_DEVICES`` for an InfiniBand or RoCE adapter (NVIDIA, Broadcom,
  or Intel's in RoCE mode), with ``FI_VERBS_DEVICE_NAME`` as well unless
  that name would also select another device on the node;
  ``FI_EFA_IFACE`` for an EFA device; ``FI_CXI_DEVICE_NAME`` for a
  Slingshot NIC; and ``FI_OPX_HFI_SELECT`` for a single Cornelis
  Omni-Path adapter. The device is named by the name those
  libraries accept -- ``mlx5_0`` -- which is the name hwloc gave it, even
  when the device was given as another name for the same adapter, such as
  its network interface; so unlike the GPU case there is no identity that
  can be missing. Nothing is set for an adapter whose fabric has no
  component behind it, or where the variable cannot name the device
  exactly. ``FI_OPX_HFI_SELECT`` takes a unit number, and is set because
  OPX opens unit *N* as the device named ``hfi1_N``; no other variable
  that takes a device *unit number* is set (``HFI_UNIT``): a unit number
  is otherwise meaningful only against the enumeration it came from, and
  a wrong one there does not fail, it quietly puts the process on another
  adapter.

  The assignment is also readable directly, whether or not a device
  variable was set, as the ``PMIX_DEVICE_ID`` key of the process's own
  job data.

Any directive can include qualifiers by adding a colon (``:``) and any
combination of one or more of the following (delimited by colons) to
the ``--mapby`` option (except where noted). A comma does not separate
qualifiers: ``--mapby device=gpu:ndev=2`` gives each process two GPUs,
while ``--mapby device=gpu,ndev=2`` names a device called
``gpu,ndev=2`` and is refused. For example:

.. code::

   --mapby package:span                  load balance across the nodes
   --mapby core:pe=2:hwtcpus             two hwthreads per process
   --mapby device=gpu:ndev=2:interleave  two GPUs each, one per package
   --mapby ppr:2:numa:pe=4               two processes per NUMA domain


* ``PE=n`` bind n CPUs to each process (can not be used in combination
  with rankfile or pe-list directives)

* ``SPAN`` load balance the processes across the allocation by treating
  the allocation as a single "super-node" (can not be used in
  combination with ``slot``, ``node``, ``seq``, ``ppr``, ``rankfile``, or
  ``pe-list`` directives). One process is placed on each object in turn,
  cycling across the nodes, so a job that does not fill the allocation
  spreads over all of it instead of filling the first nodes. On three
  4-slot nodes, ``-n 8 --mapby core:SPAN`` places 3, 3 and 2 processes,
  where ``--mapby core`` alone places 4 and 4 and leaves the third node
  empty.

* ``OVERSUBSCRIBE`` allow more processes on a node than processing
  elements. Note that this describes the whole job. It may be written in
  a per-app ``--mapby`` string, where it is taken to describe the job
  (see "Per-app-context mapping" below). An oversubscribed node still
  has at most its ``max_slots`` in use, where a hostfile gives one, and
  otherwise at most ``prte_rmaps_base_max_slots_per_node`` (default
  65534); and it holds at most ``prte_rmaps_base_max_procs_per_node``
  processes from every job, debugger daemons included (default 65534).
  Debugger daemons take no slot. A job asking for more fails to map; a
  value of 0 removes either limit.

  The defaults are not meant to protect a node from being overloaded, as
  how much a node can take depends on what the processes do. The limits of
  the operating system or the resource manager on processes and memory are
  the place for that. A site that lowers
  ``prte_rmaps_base_max_procs_per_node`` should leave room in it for
  debugger daemons, or none can be started on a node that jobs have filled.

* ``NOOVERSUBSCRIBE`` means ``!OVERSUBSCRIBE``. Note that this describes
  the whole job (see above).

* ``NOLOCAL`` do not launch processes on the same node as ``prun``. This
  qualifier may be applied per app context in an MPMD job |mdash| see
  "Per-app-context mapping" below.

* ``HWTCPUS`` use hardware threads as CPUs. The processes are bound
  to hardware threads by default, and a node whose slot count PRRTE
  determined by counting its cores offers this job one slot per
  hardware thread instead |mdash| for this job only (see the
  definition of "slot")

* ``CORECPUS`` use cores as CPU slots (default)

* ``INHERIT`` indicates that a child job (i.e., one spawned from within
  an application) shall inherit the placement policies of the parent job
  that spawned it. Note that this describes the whole job; written in a
  per-app ``--mapby`` string it is taken to describe the job.

  What the child job was itself given comes first: its own ``INHERIT`` or
  ``NOINHERIT`` decides, then the one given to its parent, and with
  neither it does not inherit. Any mapping, ranking or binding directive
  given to the child is used in place of the parent's.

  Three directives **cannot be inherited**: ``pe-list``, ``rankfile`` and
  ``seq``. Each says where the processes of one particular job go, so
  using it again would put the child on top of its parent. A child that
  inherits from a job mapped by one of them takes the default mapping and
  ranking instead, and the rest of the parent's policies as usual. To map
  a child in one of these ways, give it the directive, with its own list
  or file, when it is spawned.

* ``NOINHERIT`` means ``!INHERIT``. Note that this describes the whole
  job (see above). It also stops a child job from inheriting the
  parent's ``fwd-environment`` runtime option.

* ``FILE=<path>`` (path to file containing sequential or rankfile entries).

* ``INTERLEAVE[=<level>]`` only applies to the ``DEVICE`` directive. It
  reorders the device list so that consecutive processes land on different
  objects of the given level --- ``package`` (the default), ``numa``,
  ``l3cache``, ``l2cache`` or ``l1cache``. On a node with two GPUs per
  socket, ``device=gpu:interleave`` places the first two processes on
  different sockets rather than filling the first. ``node`` is not an
  accepted level: interleaving across nodes is what ``SPAN`` already
  expresses. A level that does not divide the devices into groups leaves
  the order unchanged, so the qualifier is safe to leave in a default
  mapping policy.

* ``SHARED[=true|false]`` only applies to the ``DEVICE`` directive. It
  permits several processes to be assigned the same device. The default is
  ``false``: a device is assigned to a process rather than subdivided
  between them, so a job asking for more processes than there are devices
  is an error unless this is given. This is a separate question from the
  ``overload-allowed`` qualifier to ``--bindto``, which concerns running
  more processes than there are CPUs.

* ``NDEV=<n>`` only applies to the ``DEVICE`` directive. It assigns *n*
  devices to each process rather than one.

  This changes what a process is placed against, and that is worth
  understanding. A process holding two GPUs attached to different NUMA
  domains is local to neither of them alone --- it is local to whatever
  contains them both. So the locality of a process becomes the **common
  ancestor** of its devices' localities, and that decides how coarse a
  binding may be. On a node with two GPUs per socket, ``ndev=2`` therefore
  makes each process package-local, which means ``--bindto package`` is
  legitimate in that case and remains an error without ``ndev``.

  A *finer* binding is chosen from the devices' own localities, not from
  anywhere in that ancestor: ``--bindto numa`` binds to the NUMA domain of
  one of the process's GPUs, and ``--bindto core`` to a core in one of them
  --- never to a part of the package that is local to neither.

  Devices are handed out in groups, and a group is kept under one PCI root
  complex wherever the counts allow. A process driving devices under two
  root complexes can do much worse than one using fewer devices under a
  single complex, and GPU peer-to-peer traffic between complexes crosses
  the CPU interconnect, where it is offered at all. So the devices under
  each root complex are cut into whole groups first, in PCI bus order, and
  the devices left over from every complex are pooled and grouped after
  them; those last groups are the only ones that span complexes, and a job
  with fewer processes never gets them. The number of groups is the same
  either way. Where no complex holds enough devices for a whole group, the
  groups are simply consecutive devices in bus order.

  Keeping a group under one complex usually makes it local to less of the
  machine, so a binding a spanning group admitted can be refused for it: on
  a node whose dual-port NIC is the only pair under one complex,
  ``--mapby device=nic:ndev=2 --bindto package`` is refused for that pair,
  exactly as ``--mapby device=nic --bindto package`` is for any one of its
  ports.

  The ``INTERLEAVE`` qualifier turns the root-complex grouping off: with it,
  groups are taken as consecutive runs of the interleaved order, which is
  what asking for both means. On a node with two GPUs per socket,
  interleaving across packages and then taking ``ndev=2`` gives each process
  one GPU from each socket.

* ``NIC[=<n>]`` only applies to the ``DEVICE`` directive, and only when the
  devices are GPUs. In addition to its GPUs, each process is assigned *n*
  NICs (one when *n* is not given) from the PCI root complexes of those
  GPUs. A process told which GPU it has is otherwise left to guess which NIC
  goes with it, and every communication library guesses differently; PRRTE
  placed the GPU, so it can say. For example::

     --mapby device=gpu:nic           each GPU with the NIC beside it
     --mapby device=gpu:ndev=2:nic=2  two GPUs and their two NICs

  Where a GPU's root complex carries NICs with an OpenFabrics (RDMA)
  device, only those are candidates: a plain Ethernet port beside them is
  named to no communication library, so it is never used to make up the
  count. Among the candidates, one behind the same PCIe switch as the GPU
  is preferred, then one with the faster PCIe link (which keeps a
  management port beside the GPU from being chosen over the fabric NIC
  next to it), then one fewer processes have been given, so that GPUs
  sharing a complex get different NICs while there are enough of them.
  Processes sharing a GPU (``SHARED``) share its NICs.

  If a GPU's root complexes hold fewer candidates than *n*, the job is not
  mapped, and the error gives the most that every process on the node can
  be given. On an AWS p5.48xlarge, for example, each H100 shares its
  complex with four EFA devices and four ENA Ethernet ports, so ``nic=4``
  gives each process its four EFA devices and ``nic=8`` is refused. A GPU
  whose root complex has no NIC at all is still assigned, and its process
  gets no NIC rather than one from elsewhere, since naming a distant NIC to
  the libraries would override their own choice; the job is told so, once.
  Placement and binding are decided by the GPUs alone.

  The NICs are reported with the GPUs, in the ``PMIX_DEVICE_ID`` key of the
  process's job data, and are named to the libraries that will use them
  through the same variables a ``--mapby device=nic`` assignment sets.

* ``ORDERED`` only applies to the ``PE-LIST`` option to indicate that
  procs are to be bound to each of the specified CPUs in the order in
  which they are assigned (i.e., the first proc on a node shall be
  bound to the first CPU in the list, the second proc shall be bound
  to the second CPU, etc.)

.. note:: Directives and qualifiers are case-insensitive and can be
          shortened to the minimum number of characters to uniquely
          identify them. Thus, ``L1CACHE`` can be given as ``l1cache`` or
          simply as ``L1``. A shortening that fits more than one of them
          is refused rather than guessed at |mdash| ``N`` could be
          ``NUMA`` or ``NODE``, and ``:S`` could be ``SPAN`` or
          ``SHARED`` |mdash| as is a value given to one that takes none:
          ``SPAN=false`` is an error, not ``SPAN``.

The type of CPU (core vs hwthread) used in the mapping algorithm
is determined as follows:

* by user directive on the command line via the HWTCPUS qualifier to
  the ``--mapby`` directive

* by setting the ``mapby`` MCA parameter to include the ``HWTCPUS``
  qualifier (e.g., ``--prtemca mapby :HWTCPUS`` when starting the
  DVM). This parameter sets the default value for a PRRTE DVM |mdash|
  qualifiers are carried across to DVM jobs started via ``prun`` unless
  overridden by the user's command line

* defaults to CORE in topologies where core CPUs are defined, and to
  hwthreads otherwise.

If your application uses threads, then you probably want to ensure that
you are either not bound at all (by specifying ``--bindto none``), or
bound to multiple cores using an appropriate binding level or specific
number of processing elements per application process via the ``PE=#``
qualifier to the ``--mapby`` command line directive.

.. rubric:: Per-app-context mapping (MPMD jobs)

In a multi-program multiple-data (MPMD) job, each application context
separated by ``:`` on the ``prun`` command line may carry its own
``--mapby``, ``--rankby``, and ``--bindto`` directives.

Which app such a directive describes follows one rule: the *first* app
segment is where the command line speaks for the job. A directive
written there and nowhere else applies to the whole job, however many
apps follow. A directive written on any later app describes that app
alone; apps that were given none take the ordinary defaults, since an
app that says nothing is not agreeing with one that did.

Examples:

.. code::

   prun --mapby core -n 4 app1 : -n 2 app2

Both apps are mapped by core: the only directive is on the first app,
so it describes the job.

.. code::

   prun --mapby core -n 4 app1 : --mapby node --rankby fill -n 2 app2

Here ``app1`` is mapped by core and ``app2`` is mapped by node with fill
ranking. No binding directive was given, so both apps take the default
binding policy.

.. code::

   prun -n 4 app1 : --mapby node -n 2 app2

Only ``app2`` is mapped by node; ``app1`` takes the default mapping.

.. code::

   prun --mapby slot:nolocal -n 8 app1 : --mapby slot -n 1 app2

Here ``app1`` is excluded from the head node while ``app2`` may run
anywhere, including the head node.

Every mapping policy may be given per app |mdash| ``seq``, ``rankfile``,
``ppr:N:obj`` and ``pe-list=...`` included, each with the file or
pattern it needs |mdash| so two apps of one job may be placed by two
different mapping components. ``--display map-devel`` names the
component that placed each app.

Qualifiers that describe the whole job:

* ``OVERSUBSCRIBE`` / ``NOOVERSUBSCRIBE`` and ``INHERIT`` /
  ``NOINHERIT`` describe the job, not an app, so wherever they are
  written they are applied to the job. Apps that say nothing about them
  are silent, not dissenting; only apps that answer the same question in
  *opposite* ways are refused, and that aborts the job with an error.

* ``NOLOCAL`` *may* be applied per app. It prevents that specific app's
  processes from running on the head node without affecting other apps.

Per-app directives can also be supplied via the ``PMIx_Spawn`` API by
placing ``PMIX_MAPBY``, ``PMIX_RANKBY``, ``PMIX_BINDTO`` and ``PMIX_PPR``
keys in the per-app ``info[]`` array on the corresponding ``pmix_app_t``.
On that path there is no "first app" rule: the array a key was written
in says what it describes.

Note that ``PMIX_MAPPER`` is *not* supported, per job or per app, and a
spawn request carrying it is refused. Naming a mapping component says
nothing that ``PMIX_MAPBY`` has not already said |mdash| the mapping
policy is what selects the component |mdash| and the two can contradict
each other. Describe the placement you want with ``PMIX_MAPBY`` and let
PRRTE choose the component that performs it.

A more detailed description of the mapping, ranking, and binding
procedure can be obtained via the ``--help placement`` option.
