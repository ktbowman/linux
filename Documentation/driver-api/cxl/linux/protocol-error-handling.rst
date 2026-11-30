.. SPDX-License-Identifier: GPL-2.0

==============================
CXL Protocol Error Handling
==============================

CXL devices report protocol-layer failures (CXL.cachemem RAS) as PCIe AER
Internal Errors: PCI_ERR_COR_INTERNAL for correctable events and
PCI_ERR_UNC_INTN for uncorrectable events. The actual fault information
lives in CXL RAS capability registers, not in the PCIe AER status registers.

The kernel routes every CXL Internal Error through a producer/consumer
pipeline shared by all CXL device types: Root Ports, Upstream/Downstream
Switch Ports, Endpoints, and Restricted CXL Devices (RCDs).

Errors are delivered by one of two mechanisms. On native-AER platforms the
kernel takes the AER interrupt and reads the CXL RAS registers itself. On
firmware-first (CPER/GHES) platforms, platform firmware handles the error
and hands the kernel a CPER record. That path is trace-only. Both converge
on the same cxl_core RAS handlers.


Architecture
============

Two error planes run side by side:

* The **PCIe AER plane** handles native PCIe errors (receiver overflows,
  malformed TLPs, completion timeouts, etc.). This includes CXL.io, which
  is functionally PCIe and reports through native AER status registers.
* The **CXL protocol error plane** handles CXL.cachemem (CXL.cache and
  CXL.mem) protocol errors. These have no native AER status. They are
  signaled as AER Internal Errors, with the fault detail held in the CXL
  RAS capability registers. The AER core forwards them to cxl_core via a
  dedicated kfifo. cxl_core reads the CXL RAS registers, emits trace
  events, and applies recovery/panic policy.

The boundary between the two planes is enforced by is_cxl_error() in
aer_cxl.c. It checks info->is_cxl, the PCIe device type (Endpoint,
Root Port, Upstream, or Downstream), and whether the AER status word
indicates an internal error. RC_EC (RCEC) devices take a separate path:
is_cxl_error() requires both an internal error and that CXL enrolled the
RCEC by unmasking its INTN, which is_cxl_enrolled_rcec() answers from the
enrollment index. The consumer then walks the RCEC to reach the
associated RCDs.

The pipeline:

1. **Producer** (aer_cxl.c), the AER threaded handler
   context. Classifies and enqueues a struct cxl_proto_err_work_data
   into the kfifo.
2. **Queue**, the AER-CXL kfifo plus a backing work_struct.
3. **Consumer** (cxl_core/ras.c), workqueue context. Resolves the CXL
   port topology and dispatches to CE/UE handlers.


AER handlers vs RAS handlers
============================

Two distinct handler layers cooperate. Keeping them separate is central to
the design:

* **AER handlers** run in PCIe AER context (aer.c, aer_cxl.c). They own
  the PCIe side: they observe the Internal Error, classify it with
  is_cxl_error(), and act only as the *producer*. They enqueue a work item
  into the AER-CXL kfifo. AER handlers never touch the
  CXL RAS capability registers and, in the normal path, make no
  recovery/panic decision. The one exception is kfifo overflow: if the
  AER-CXL kfifo is full, cxl_forward_error() drops a correctable error but
  panics on a non-correctable one, since a dropped uncorrectable protocol
  error can no longer be confirmed via CXL RAS (see "Severity policy").

* **RAS handlers** run in cxl_core (cxl_core/ras.c, cxl_core/ras_rch.c).
  They are the *consumers*: they read the CXL RAS capability registers,
  emit the CXL trace events, and apply the CE/UCE severity policy (clear
  correctable status, or panic on an uncorrectable error). A RAS handler
  is where the actual CXL fault information is decoded, because that
  information lives in the RAS registers, not in the PCIe AER status word.

The AER handler and the RAS handler are decoupled by the kfifo: it separates
the built-in PCIe AER code from the loadable ``cxl_core`` module, and it lets
correctable errors be handled asynchronously instead of in the AER interrupt
thread. The same RAS decode is reached through three different entry paths:

* the AER-CXL kfifo consumer (native AER, VH and RCH),
* the pci_error_handlers .error_detected callback (fatal EP/RCD UCE, where
  no AER status is available), and
* the CPER-CXL kfifo consumer (firmware-first CPER/GHES, trace-only).

The first two paths share the same decode and severity policy (read the
RAS registers, panic on an uncorrectable error).
They differ only when the RAS registers are unmapped: the AER kfifo path
reaches cxl_do_recovery() only after a CXL internal error is confirmed and
so panics on an unmapped RAS block, while the .error_detected path has no
such prior confirmation and instead skips the read without panicking.
The CPER path differs: it is firmware-first and trace-only. It emits the
CXL trace events but does not call cxl_do_recovery() and never panics (see
the "CPER / firmware-first flow" and "Severity policy" sections below).


Topologies
==========

Virtual Hierarchy (VH)
----------------------

Standard PCIe topology: Root Port, optional switch (Upstream Port with one
or more Downstream Ports), and Endpoints. Each component raises Internal
Errors directly via the Root Port's AER interrupt.

Producer: cxl_forward_error() in aer_cxl.c.

Restricted CXL Host (RCH)
--------------------------

A Root Complex Event Collector (RCEC) aggregates errors from RCDs attached
as Root Complex Integrated Endpoints. The AER driver enqueues the RCEC
itself into the kfifo via cxl_forward_error(). The consumer then walks
the RCDs beneath the RCEC via pcie_walk_rcec().

Producer: cxl_forward_error() in aer_cxl.c enqueues the RCEC pdev.
Consumer: __cxl_proto_err_work_fn() calls pcie_walk_rcec() to reach
each associated RCD.


Error flow
==========

.. code-block:: text

   CXL device raises AER Internal Error
   (PCI_ERR_COR_INTERNAL or PCI_ERR_UNC_INTN)
                        |
                        v
   +-------------------------------------------------+
   | AER core (aer.c)                                |
   |   aer_irq() [hardirq -> kfifo -> threaded IRQ]  |
   |   aer_isr() -> aer_isr_one_error()              |
   |   -> find_source_device()                       |
   |   -> handle_error_source(dev, info)             |
   +-------------------------------------------------+
                        |
                        v
   +-------------------------------------------------+
   | handle_error_source() dispatch                  |
   |                                                 |
   |   1. if is_cxl_error():                         |
   |        cxl_forward_error()                      |
   |        [enqueue to kfifo; all CXL types         |
   |         including RC_EC]                        |
   |                                                 |
   |        if RC_EC and is_aer_cxl_only_error():    |
   |          clear status, return                   |
   |          [no AER recovery]                      |
   |                                                 |
   |   2. pci_aer_handle_error()                     |
   +-------------------------------------------------+
                        |
               (kfifo -> workqueue)
                        |
                        v
   +-------------------------------------------------+
   | __cxl_proto_err_work_fn() consumer              |
   |                                                 |
   |   if pci_pcie_type(pdev) == RC_EC:              |
   |     pcie_walk_rcec()                            |
   |       -> cxl_rch_collect_rciep()                |
   |          [collect RCiEPs under pci_bus_sem]     |
   |     guard(device)(cxl_port_dport_host(port))    |
   |     for each RCiEP:                             |
   |       cxl_rch_rciep_dport()                     |
   |         [RCH dport RAS only]                    |
   |     return                                      |
   |                                                 |
   |   cxl_handle_pdev_proto_error()                 |
   |     [VH: EP/RP/USP/DSP RAS]                     |
   +-------------------------------------------------+
                |                        |
                v                        v
   +--------------------------+  +--------------------------+
   | CE                       |  | UCE                      |
   |   cxl_handle_cor_ras()   |  |   cxl_do_recovery()      |
   |   trace + clear status   |  |   read RAS status        |
   |                          |  |   trace + panic          |
   +--------------------------+  +--------------------------+

cxl_do_recovery() first checks whether the CXL RAS register block is
mapped. If it is not (to_ras_base() returns NULL), the kernel panics
immediately without reading any register or emitting a trace event,
because a signaled UCE cannot be confirmed or cleared. Otherwise it
reads the CXL RAS uncorrectable status register. If UE bits are set, it
emits the trace event and panics. If no bits are set (e.g. RAS mapped but
error already cleared), it logs a debug diagnostic and returns without
action, allowing the caller to proceed with normal AER recovery.

The consumer reaches cxl_handle_proto_error() only after the topology
lookups succeed: it returns early (dropping the event) if the parent port
is not found, if the port host device is unbound, or if the dport is not
found for a Root Port or Downstream Port. A UCE enqueued to the kfifo can
therefore be discarded without a panic if the topology is torn down or not
yet registered between enqueue and consumer execution.


Fatal UCE flow for Endpoints and RCDs
=====================================

For a fatal (AER_FATAL) uncorrectable error, aer_get_device_error_info()
reads the AER uncorrectable status register only for Root Ports, RC Event
Collectors, and Downstream Ports. It skips the read for Endpoints and
Upstream Ports because their link is presumed down. With info->status left
zero, is_cxl_error() cannot classify the event as a CXL protocol error, so
it never enters the AER-CXL kfifo. This is a severity/device-type property,
not an RCH-specific one: it affects every Endpoint (VH Endpoint and RCD
alike) and every Upstream Port.

Endpoints instead reach the RAS handler through the pci_error_handlers
.error_detected callback (cxl_pci_error_detected()), which is registered by
the cxl_pci driver and fires for both VH Endpoints and RCDs. The path is
the same for both: the Endpoint Port's RAS registers are read and the panic
policy applied. An RCD's RCH Downstream Port RAS registers are not read
here. They are handled by the RCEC path described under "RCH special
case":

.. code-block:: text

   Fatal UCE on Endpoint (VH Endpoint or RCD; link down, no AER status)
                        |
                        v
   +----------------------------------------------------+
   | PCIe core error recovery                           |
   |   pcie_do_recovery()                               |
   |   -> report_error_detected()                       |
   |   -> cxl_pci_error_detected()                      |
   |      [pci_error_handlers callback in cxl_core/     |
   |       ras.c; the RAS handler, NOT the AER kfifo]   |
   +----------------------------------------------------+
                        |
                        v
   +----------------------------------------------------+
   | cxl_pci_error_detected()                           |
   |                                                    |
   |   lock port->dev                                   |
   |   if port->dev.driver == NULL:                     |
   |     return DISCONNECT [port unbound]               |
   |                                                    |
   |   cxl_handle_ras(port, NULL, to_ras_base(...),     |
   |                  pdev->dsn)                        |
   |     [EP RAS read, runs for every channel state;    |
   |      on a dead link readl() == 0xFFFFFFFF sets     |
   |      all UE bits -> panic; if RAS is unmapped      |
   |      the read is skipped and no panic]             |
   |                                                    |
   |   if ue: panic("CXL: uncorrectable ...")           |
   |                                                    |
   |   else switch (channel state):                     |
   |     io_normal    -> CAN_RECOVER                    |
   |     io_frozen    -> release driver, NEED_RESET     |
   |     perm_failure -> DISCONNECT                     |
   +----------------------------------------------------+

This path handles both severities: a non-fatal EP UCE arrives as
pci_channel_io_normal and a fatal EP UCE as pci_channel_io_frozen. Either
way the CXL RAS read runs first, so a real CXL.mem UCE always panics. When
no CXL UE bit is set, or when the RAS block is unmapped and the read is
skipped, the channel state drives ordinary AER recovery. Endpoint unbind
therefore does not depend on the AER-status-to-RAS coupling that the kfifo
path relies on.

Upstream Ports bound to portdrv have no such .error_detected callback and
fall back to standard AER recovery. This is a known limitation.


CPER / firmware-first flow
==========================

On firmware-first platforms, CXL protocol errors are delivered by platform
firmware as an ACPI CPER record (CPER_SEC_CXL_PROT_ERR) instead of a native
AER interrupt. These records already contain a snapshot of the CXL RAS
capability registers, so the RAS handler does not read hardware. It only
emits trace events. Firmware-first is therefore trace-only and never
panics or drives recovery. The platform owns the recovery decision.

CPER protocol-error records are delivered by one of two firmware-first
producers, both of which call cxl_cper_post_prot_err():

* **GHES/APEI** (ghes.c) - the common firmware-first path. ghes_do_proc()
  dispatches CPER_SEC_CXL_PROT_ERR sections to cxl_cper_post_prot_err().
* **Extended Log** (acpi_extlog.c) - the Intel Extended Log path, used on
  platforms that implement ELOG (MCG_ELOG_P). extlog_print() dispatches
  CPER_SEC_CXL_PROT_ERR sections to the same cxl_cper_post_prot_err().

cxl_cper_post_prot_err() enqueues a struct cxl_cper_prot_err_work_data into
a dedicated CPER-CXL kfifo (cxl_cper_prot_err_fifo, depth 8) and schedules
the cxl_core consumer work item. The consumer path below is identical for
both producers.

.. code-block:: text

   Platform firmware CPER record (CPER_SEC_CXL_PROT_ERR)
                    |
        +-----------+-----------+
        |                       |
        v                       v
   +------------------+   +------------------+
   | GHES/APEI        |   | Extended Log     |
   | (ghes.c)         |   | (acpi_extlog.c)  |
   |  ghes_do_proc()  |   |  extlog_print()  |
   +------------------+   +------------------+
        |                       |
        +-----------+-----------+
                    |
                    v
   +------------------------------------------+
   | cxl_cper_post_prot_err()                 |
   |   kfifo_put(CPER-CXL)                    |
   |   schedule_work()                        |
   +------------------------------------------+
                    |
                    v
   +------------------------------------------+
   | CPER-CXL kfifo + work_struct             |
   +------------------------------------------+
                    |
                    v
   +------------------------------------------+
   | cxl_cper_prot_err_work_fn() consumer     |
   | (cxl_core/ras.c)                         |
   |   drain kfifo ->                         |
   +------------------------------------------+
                    |
                    v
   +------------------------------------------+
   | cxl_cper_handle_prot_err()               |
   |   pci_get_domain_bus_and_slot()          |
   |   find_cxl_port_by_dev()                 |
   |   guard(device)(cxl_port_dport_host())   |
   |   if !is_cxl_endpoint(port):             |
   |     cxl_pci_find_dport()                 |
   |                                          |
   |   if CE: trace correctable               |
   |   else:  trace uncorrectable             |
   |   [trace-only; no panic,                 |
   |    no cxl_do_recovery()]                 |
   +------------------------------------------+

The consumer work item is registered with GHES via
cxl_cper_register_prot_err_work() when cxl_core loads and torn down with
cxl_cper_unregister_prot_err_work(), which cancels any pending work and
resets the kfifo so stale records are not replayed on the next module load.


Severity policy
===============

**CE** - cxl_handle_cor_ras() reads the CXL RAS correctable status register,
clears set bits, and emits a cxl_aer_correctable_error trace event. No
recovery action.

**UCE (non-fatal, and fatal on Root Port/Downstream Port)** -
cxl_do_recovery() reads the CXL RAS uncorrectable status register. If UE
bits are set, the kernel panics. If the CXL RAS register block is not
mapped (to_ras_base() returns NULL), cxl_do_recovery() panics before any
register read and emits no trace event, since the UCE cannot be confirmed.
CXL.cachemem traffic cannot be safely recovered once an uncorrectable error
is signaled. Continuing risks silent data corruption. This panic policy
applies to the native AER path. On firmware-first (CPER/GHES) platforms the
CPER handler emits trace events only and does not call cxl_do_recovery().

**kfifo overflow** - if the AER-CXL kfifo is full when the producer
(cxl_forward_error()) tries to enqueue, a correctable error is dropped with
a ratelimited log message, but a non-correctable error triggers an
immediate panic() from the AER handler itself. A dropped uncorrectable
protocol error can no longer be confirmed or recovered via CXL RAS and may
signal lost cache coherency over HDM memory in active use, so it is
collapsed to the same conservative outcome as a confirmed UCE. If no
consumer is registered (cxl_core not loaded), cxl_forward_error() drops
the error with a log message instead. Both cases represent the AER handler,
rather than a RAS handler, making the disposition decision.

**Fatal UCE on EP/USP** - A fatal event brings the link down, so the AER
core reads no AER status and is_cxl_error() cannot enqueue the event to the
kfifo. Endpoints and RCDs are instead handled through the
pci_error_handlers .error_detected callback (cxl_pci_error_detected()),
which reads the CXL RAS registers when they are mapped and panics on any UE
bit. If the RAS registers are unmapped the read is skipped without a panic,
because this path has no prior confirmation that the error is CXL internal.
Upstream Ports bound to portdrv fall back to standard AER recovery, a known
limitation. See "Fatal UCE flow for Endpoints and RCDs" above for the full
path and channel-state handling.


RCH special case
================

When the consumer sees pci_pcie_type(pdev) == PCI_EXP_TYPE_RC_EC, it
walks the RCEC via pcie_walk_rcec(). The walk runs under pci_bus_sem read
and only collects the RCiEPs, taking a pci_dev reference on each. The
consumer then takes the RCH Downstream Port host lock once, after the walk
returns, and holds it across the whole loop. For each RCiEP,
cxl_rch_rciep_dport() resolves the dport and reads the RCH Downstream
Port's AER capability registers through the RCRB, not standard config
space. cxl_handle_rdport_errors() then decodes them.

Only the RCH Downstream Port's registers are read. The RCD's own RAS
register block is not read on this path. cxl_port_dport_host() returns
port->uport_dev for a root port and &port->dev for every other port. Here
"root port" means the CXL root port, the one for which is_cxl_root() is
true, not a PCIe Root Port.

An RCEC that conveys only CXL protocol errors does not fail. When
is_aer_cxl_only_error() reports that the only unmasked status bits are the
Internal Error bit (and optionally the Log Overflow bit, PCI_ERR_COR_LOG_OVER,
which is also accepted as CXL-only), handle_error_source() clears the matching
correctable or uncorrectable status register, calls cxl_forward_error(), then
clears the Device Status register, and returns without calling
pci_aer_handle_error(). Masked bits are ignored, and no other bit counts as a
CXL error. The RCEC therefore does not enter AER recovery and does not emit a
recovery uevent for an error that cxl_core already owns.

AER status ownership is split between the two layers, and the split is
forced by the topology, not chosen. An internal error on an RCEC is
resolved by the AER core in handle_error_source(). When
is_aer_cxl_only_error() reports that Internal Error is the only unmasked
bit, the AER core clears the AER status register, calls cxl_forward_error(),
clears the Device Status register, and returns before pci_aer_handle_error().
No recovery runs on the RCEC.

For a single-source RCEC internal error, find_source_device() resolves the
error to the RCEC itself and does not add the RCD to its device list, so
pci_aer_handle_error() and pcie_do_recovery() only run on the RCEC, and the
RCD is reachable only through pcie_walk_rcec() from cxl_core. The AER core
does reach an RCD in two other cases: when the RCD reports a fatal or
non-fatal error with its own Requester ID, and when multi_error_valid walks
the associated RCiEPs.

Any other CXL internal error on an RCEC, and every CXL internal error on a
Root Port, Downstream Port, Upstream Port, or Endpoint, is forwarded with
cxl_forward_error() and then handed to pci_aer_handle_error() as well. That
keeps the standard AER recovery for the bits the CXL consumer does not own.

An RCD is an RCiEP, so it has no AER interrupt of its own. Its errors reach
the AER core only through the RCEC, which reads the RCD's AER status with
find_source_device() and pcie_walk_rcec(), and clears it in
handle_error_source() via pci_aer_handle_error(). aer_get_device_error_info()
only reads the AER status; it does not write config space. cxl_core reads the
RCH Downstream Port's registers through the RCRB on the same interrupt. The
two layers therefore observe the same error from different registers, and
the RCD AER path is processed before the error is forwarded to cxl_core.

For an uncorrectable error the kfifo consumer is flushed first. A
correctable error is logged and cleared by the consumer on its own
schedule, so the clear does not wait for the worker.

Trace events
============

Two trace events cover all device types and both the native AER and
CPER/GHES firmware-first paths:

* cxl_aer_correctable_error
* cxl_aer_uncorrectable_error

Fields:

* ``memdev`` - memdev name for Endpoints; empty for non-Endpoints.
* ``port`` - CXL port device name.
* ``dport`` - Downstream Port device name; empty when not applicable.
* ``host`` - for an Endpoint, the Endpoint's PCI device name; otherwise
  the uport device name.
* ``serial`` - PCI Device Serial Number from pdev->dsn (cached at
  enumeration, with no config-space read in the error path).
* ``status`` - the CXL RAS capability status for the class being reported,
  after masking with ``~mask``.
* ``first_error`` - uncorrectable only; the first error bit set.
* ``header_log`` - uncorrectable only; 128 u32, the rasdaemon ABI layout.
  Only the first 16 dwords are hardware data, the rest are zero-filled.


Interrupt masking
=================

CXL Internal Error bits (PCI_ERR_UNC_INTN and PCI_ERR_COR_INTERNAL) are
unmasked in the AER capability only after the CXL RAS register block is
successfully mapped. For a Root Port, Downstream Port, Upstream Port, or
Endpoint, cxl_dport_map_ras() and devm_cxl_port_ras_setup() register a
devm teardown action that restores the mask when the port or dport is
removed, ensuring clean state after driver removal.

An RCEC has no CXL RAS register block of its own. Its INTN is
enrolled by cxl_rch_enroll_rcec() and unmasked by cxl_rch_unmask_rcec(),
both called from the RCD's cxl_pci_probe(). Enrollment and unmasking are
separate steps so that is_cxl_error() recognizes the RCEC before its INTN
is live. The unmask is not called from the RCH Endpoint Port probe
because that would invert the lock order. pci_rciep_to_rcec() takes
pci_bus_sem, and the AER consumer takes pci_bus_sem before it takes the
Endpoint Port device lock. The cxl_pci probe holds only the RCD's device
lock, which the consumer never takes. The RCEC outlives the RCD and may
still serve other RCDs, so its mask is not restored on RCD unbind. At
module exit cxl_ras_exit() unregisters the kfifo consumer and then calls
cxl_unenroll_rcec_all(), which drains the enrollment index without
re-masking. An RCEC that was unmasked therefore stays unmasked with no
consumer registered.

The next internal error it raises is not forwarded.
is_cxl_enrolled_rcec() consults the same index, which is empty, so
is_cxl_error() reports false and handle_error_source() falls through to
pci_aer_handle_error() and standard PCIe AER recovery rather than
dropping the error. The window where the consumer is gone but the index
still holds entries lasts only inside cxl_ras_exit().

cxl_rch_enroll_rcec() records the RCEC in the index keyed by segment:BDF,
which is_cxl_enrolled_rcec() consults so that an RCEC is classified as CXL
only if CXL itself unmasked its INTN. The entry is erased when the index
is drained, so a replacement device at the same address does not inherit
the enrollment.

The RCD's own Internal Error bits are unmasked once the RCD's RAS
register block is mapped, by cxl_endpoint_ras_unmask() in the Endpoint
Port probe. Until that unmask happens the RCD reports no internal error.


Source files
============

.. list-table::
   :header-rows: 1

   * - File
     - Role
   * - drivers/pci/pcie/aer.c
     - AER core; IRQ, dispatch
   * - drivers/pci/pcie/aer_cxl.c
     - CXL AER producer; AER-CXL kfifo
   * - drivers/cxl/core/ras.c
     - RAS handlers; AER-CXL and CPER-CXL kfifo consumers;
       .error_detected callback (cxl_pci_error_detected)
   * - drivers/cxl/core/ras_rch.c
     - RCH Downstream Port RAS handling
   * - drivers/acpi/apei/ghes.c
     - CPER/GHES producer; CPER-CXL kfifo
   * - drivers/acpi/apei/ghes_helpers.c
     - CPER record validation and work-data setup helpers
   * - drivers/acpi/acpi_extlog.c
     - CPER/Extended Log producer; calls cxl_cper_post_prot_err()
