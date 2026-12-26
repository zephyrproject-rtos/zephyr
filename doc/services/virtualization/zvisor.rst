.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

.. _zvisor:

ZVisor
######

.. contents::
   :local:
   :depth: 2

ZVisor is a static partitioning Type-1 hypervisor subsystem. It lets a Zephyr application run
directly as the host OS while hosting isolated virtual machines on the same SoC. Each virtual
machine is statically assigned its CPUs, memory, and peripheral devices in the host devicetree.

Overview
********

.. figure:: images/zvisor_architecture.svg
   :align: center
   :alt: ZVisor static partitioning architecture showing the Zephyr host application, isolated
         virtual machines with optional shared RAM, the ZVisor core and architecture backend,
         and statically partitioned physical SoC hardware.

   ZVisor static partitioning architecture

ZVisor partitions platform resources at build time:

* **Dedicated CPUs**: Each virtual CPU is pinned to a single physical CPU and never shares that CPU
  with another virtual machine. In a pure hypervisor setup with no host application threads, CPU 0
  may be assigned to a virtual machine; when the host runs its own threads or services, reserve
  CPU 0 (and any additional host CPUs) for the host.
* **Host-provided isolated memory**: Both private and shared guest RAM are carved from host
  ``/reserved-memory`` regions. Private RAM is exclusive to one virtual machine and cleared on
  every reset. Explicit shared memory regions allow communication between virtual machines or with
  the host and persist across resets.
* **Direct device assignment**: Peripherals are passed through directly to a guest via hardware
  second-stage translation, with optional address and interrupt remapping.

Guest physical address mappings are declared statically in the host devicetree and enforced by
hardware second-stage translation for private RAM, shared RAM, and passthrough MMIO. Emulated
virtual devices remain unmapped so guest accesses trap to ZVisor.

Architecture Support
====================

ZVisor requires architecture-specific hardware virtualization support. It currently supports
arm64:

* Runs the Zephyr host at Non-secure EL2 (without VHE) and guests at EL1.
* Enforces per-VM Stage-2 mappings (private RAM, non-executable shared RAM, and passthrough MMIO),
  emulates GICv3 and PSCI 1.0 (``CPU_ON``, ``CPU_OFF``, ``CPU_SUSPEND``, ``AFFINITY_INFO``,
  ``SYSTEM_OFF``, and ``SYSTEM_RESET``), and forwards interrupts for the hardware virtual timer.
* Reference targets are ``qemu_cortex_a53/qemu_cortex_a53/smp_el2`` and
  ``rock_5b/rk3588/smp_el2``.

Arm64 backend limitations:

* **Host privilege level**: On non-VHE EL2, host application threads, drivers, and callbacks run at
  EL2 with full access to hypervisor and guest memory; :kconfig:option:`CONFIG_USERSPACE` is not
  available in this mode.
* **Translation and interrupts**: Stage 2 passthrough MMIO uses 4 KiB pages, and assigned device
  interrupts must be level-triggered GIC SPIs.
* **Exception classification**: Guest SError containment is classified from ``ESR_EL2`` syndrome
  fields rather than hardware origin tracing; unexpected physical FIQs and uncontained SErrors
  follow :c:func:`k_panic` / :c:func:`z_fatal_error`.
* **CPU features**: Floating point and Advanced SIMD are supported; SVE, PMU, debug registers, and
  nested virtualization are not.

Configuration
*************

ZVisor Core
===========

Enable :kconfig:option:`CONFIG_ZVISOR` in the host application along with a
:dtcompatible:`zephyr,zvisor` node in the host devicetree. The host kernel configuration requires
:kconfig:option:`CONFIG_SMP`, :kconfig:option:`CONFIG_SCHED_CPU_MASK`, and
:kconfig:option:`CONFIG_SCHED_CPU_MASK_PIN_ONLY` (in addition to MMU, data cache management, and
preemptive multithreading).

Core runtime options:

* :kconfig:option:`CONFIG_ZVISOR_VCPU_STACK_SIZE`: host kernel stack size per virtual CPU thread.
* :kconfig:option:`CONFIG_ZVISOR_VCPU_THREAD_PRIORITY`: preemptible priority of virtual CPU
  threads.
* :kconfig:option:`CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS`: maximum wait time for virtual CPUs to exit
  during stop, reset, or destroy.
* :kconfig:option:`CONFIG_ZVISOR_LOG_LEVEL`: ZVisor log verbosity when
  :kconfig:option:`CONFIG_LOG` is enabled.

ARM64 Backend
=============

The arm64 backend is enabled automatically with :kconfig:option:`CONFIG_ZVISOR` when the host
enables :kconfig:option:`CONFIG_ARM64_KERNEL_EL2`, :kconfig:option:`CONFIG_ARM64_PAGE_SIZE_4KB`,
:kconfig:option:`CONFIG_FPU_SHARING`, and :kconfig:option:`CONFIG_GIC_V3`.

ARM64 host options:

* :kconfig:option:`CONFIG_ZVISOR_ARM64_VGIC3_MAX_SPIS`: number of virtual GICv3 shared peripheral
  interrupts (default 32, rounded up to a multiple of 32).
* :kconfig:option:`CONFIG_MAX_XLAT_TABLES`: raise when host EL2 page tables map many guest or
  shared memory regions.

Guest
=====

For guests running on :zephyr:board:`zvisor_vm_arm64`:

* Multi-CPU guests require :kconfig:option:`CONFIG_SMP` and
  :kconfig:option:`CONFIG_MP_MAX_NUM_CPUS`.
* When raising :kconfig:option:`CONFIG_ZVISOR_ARM64_VGIC3_MAX_SPIS` above 32 on the host, raise
  :kconfig:option:`CONFIG_SOC_ZVISOR_ARM64_NUM_IRQS` in the guest configuration above the highest
  interrupt number used by the guest.

Defining Virtual Machines
*************************

Virtual machines are declared as :dtcompatible:`zephyr,zvisor-vm` children of a
:dtcompatible:`zephyr,zvisor` node in the host application devicetree overlay, without modifying
existing host board devicetree files. Each VM node reuses standard Zephyr devicetree bindings and
node definitions (the same ones used by the host) to describe guest CPUs, memory, interrupt
controller, timer, PSCI, and passthrough peripherals, plus ``zephyr,zvisor-*`` properties that map
them to existing host resources:

.. code-block:: devicetree

   #include <zephyr/dt-bindings/interrupt-controller/arm-gic.h>

   / {
       reserved-memory {
           vm0_mem: memory@46000000 {
               reg = <0x0 0x46000000 0x0 DT_SIZE_M(16)>;
           };

           shared_mem: memory@47000000 {
               reg = <0x0 0x47000000 0x0 DT_SIZE_K(4)>;
           };
       };

       zvisor {
           compatible = "zephyr,zvisor";
           #address-cells = <1>;
           #size-cells = <0>;

           vm@0 {
               compatible = "zephyr,zvisor-vm";
               reg = <0>;
               #address-cells = <2>;
               #size-cells = <2>;
               interrupt-parent = <&vm0_gic>;

               zephyr,zvisor-vcpus = <&vm0_cpu0 &{/cpus/cpu@1}>;
               zephyr,zvisor-memory = <&vm0_ram &vm0_mem>;
               zephyr,zvisor-shared-memory = <&vm0_shm &shared_mem>;
               zephyr,zvisor-passthrough = <&vm0_uart &uart1>;
               zephyr,zvisor-virtual = <&vm0_gic>;

               config {
                   zephyr,sram = <&vm0_ram>;
                   zephyr,ipc_shm = <&vm0_shm>;
                   zephyr,console = <&vm0_uart>;
               };

               cpus {
                   #address-cells = <1>;
                   #size-cells = <0>;

                   vm0_cpu0: cpu@0 {
                       compatible = "arm,cortex-a53";
                       reg = <0>;
                       device_type = "cpu";
                       enable-method = "psci";
                   };
               };

               psci {
                   compatible = "arm,psci-0.2";
                   method = "hvc";
               };

               timer {
                   compatible = "arm,armv8-timer";
                   interrupts = <GIC_PPI 13 IRQ_TYPE_LEVEL IRQ_DEFAULT_PRIORITY>,
                                <GIC_PPI 14 IRQ_TYPE_LEVEL IRQ_DEFAULT_PRIORITY>,
                                <GIC_PPI 11 IRQ_TYPE_LEVEL IRQ_DEFAULT_PRIORITY>,
                                <GIC_PPI 10 IRQ_TYPE_LEVEL IRQ_DEFAULT_PRIORITY>;
               };

               vm0_ram: memory@40000000 {
                   compatible = "mmio-sram";
                   reg = <0x0 0x40000000 0x0 DT_SIZE_M(16)>;
               };

               vm0_shm: memory@50000000 {
                   compatible = "mmio-sram";
                   reg = <0x0 0x50000000 0x0 DT_SIZE_K(4)>;
               };

               vm0_gic: interrupt-controller@8000000 {
                   compatible = "arm,gic-v3", "arm,gic";
                   reg = <0x0 0x08000000 0x0 DT_SIZE_K(64)>,
                         <0x0 0x080a0000 0x0 DT_SIZE_K(128)>;
                   interrupt-controller;
                   #interrupt-cells = <4>;
                   #address-cells = <0>;
               };

               vm0_clk: clk {
                   compatible = "fixed-clock";
                   clock-frequency = <24000000>;
                   #clock-cells = <0>;
               };

               vm0_uart: serial@a000000 {
                   compatible = "arm,pl011";
                   reg = <0x0 0x0a000000 0x0 DT_SIZE_K(4)>;
                   interrupts = <GIC_SPI 5 IRQ_TYPE_LEVEL IRQ_DEFAULT_PRIORITY>;
                   clocks = <&vm0_clk>;
                   current-speed = <115200>;
               };
           };
       };
   };

See :zephyr:code-sample:`zvisor-lifecycle` for complete QEMU and Radxa ROCK 5B overlays.

.. list-table::
   :widths: auto
   :header-rows: 1

   * - Property
     - Required
     - Purpose
   * - ``zephyr,zvisor-vcpus``
     - Yes
     - Pairs of ``<&guest_cpu &host_cpu>``
   * - ``zephyr,zvisor-boot-cpu``
     - No
     - ``reg`` of the guest boot CPU (default ``0``)
   * - ``zephyr,zvisor-memory``
     - Yes
     - Pairs of ``<&guest_ram &reserved_mem>`` for exclusive private RAM; ``config/zephyr,sram``
       selects the region holding the guest image
   * - ``zephyr,zvisor-shared-memory``
     - No
     - Pairs of ``<&guest_shm &reserved_mem>`` shared across VMs or with the host
   * - ``zephyr,zvisor-passthrough``
     - No
     - Pairs of ``<&guest_dev &host_dev>`` where ``host_dev`` is disabled in the host
   * - ``zephyr,zvisor-virtual``
     - No
     - Virtual devices emulated by the backend (for example, ``arm,gic-v3`` on arm64)

Resource conflicts (duplicate CPUs, overlapping memory or devices, unmapped guest registers, or
invalid interrupts) fail the build. Host drivers do not see guest child nodes. Platform clock,
reset, and power controllers remain owned by the host (or firmware); guests describe only fixed
clocks (such as :dtcompatible:`fixed-clock`) for passthrough peripherals.

Virtual Machine Lifecycle
*************************

.. mermaid::
   :caption: Virtual machine states
   :alt: Create moves from DEFINED to READY, image_set moves READY to STOPPED, start moves READY
         or STOPPED to RUNNING, stop or guest power-off moves RUNNING to STOPPED, reset returns to
         READY, and a fault or reload failure moves to FAULTED.

   ---
   config:
     state:
       useMaxWidth: false
   ---
   stateDiagram-v2
     direction LR
     [*] --> DEFINED
     DEFINED --> READY: create
     READY --> STOPPED: image_set
     READY --> RUNNING: start
     RUNNING --> STOPPED: stop / guest off
     STOPPED --> RUNNING: start
     RUNNING --> RUNNING: guest reset
     RUNNING --> READY: reset
     STOPPED --> READY: reset
     FAULTED --> READY: reset
     RUNNING --> FAULTED: fault / async reload error

:c:func:`zvisor_vm_destroy` transitions to :c:enumerator:`ZVISOR_VM_STATE_DEFINED` from any state.

Call :c:func:`zvisor_init` once from the host application after all assigned physical CPUs are
online, then manage virtual machines through the lifecycle API:

.. code-block:: c

   #include <zephyr/zvisor/zvisor.h>

   int err = zvisor_init();

   if (err == 0) {
           const struct zvisor_vm *vm = zvisor_vm_get_by_id(0);

           err = zvisor_vm_create(vm);
           if (err == 0) {
                   err = zvisor_vm_start(vm);
           }
   }

* :c:func:`zvisor_vm_create` loads the image, clears the remaining private RAM, and prepares vCPUs.
* :c:func:`zvisor_vm_start` boots the guest from the start of its boot RAM (reloading if
  :c:enumerator:`ZVISOR_VM_STATE_STOPPED`).
* :c:func:`zvisor_vm_stop` forces all vCPUs out of the guest without requiring guest cooperation.
* :c:func:`zvisor_vm_reset` stops the guest if running, reloads the image, and recovers from faults.
* :c:func:`zvisor_vm_info_get` and :c:func:`zvisor_vm_state_get` query static VM metadata and the
  current lifecycle state.
* :c:func:`zvisor_vm_fault_wait` waits for (or polls with ``K_NO_WAIT``) a contained guest fault
  and atomically copies the fault record while other virtual machines continue running unaffected.
* :c:func:`zvisor_vm_image_set` binds or replaces a guest image source (flash partition, filesystem,
  or bootloader-preloaded buffer) in any non-running state without rebuilding the hypervisor. Call
  it before :c:func:`zvisor_vm_create` when no embedded image is bound; calling it in
  :c:enumerator:`ZVISOR_VM_STATE_READY` moves the VM to :c:enumerator:`ZVISOR_VM_STATE_STOPPED` so
  the next :c:func:`zvisor_vm_start` loads the new image.
* Concurrent lifecycle calls on the same virtual machine return ``-EBUSY``.

Building and Binding Guests
***************************

.. mermaid::
   :caption: Guest build and image binding flows
   :alt: The host devicetree generates static VM tables for the host and per-VM devicetree files.
         Sysbuild passes the generated devicetree to guest builds and embeds the resulting binaries
         into the host. External binaries can also be embedded at build time, or standalone guests
         can be loaded at runtime with zvisor_vm_image_set().

   ---
   config:
     flowchart:
       useMaxWidth: false
   ---
   flowchart LR
       HDTS["Host Overlay (zephyr,zvisor)"] -->|"gen_edt"| VMDTS["Generated vmN.dts"]
       HDTS -->|"gen_edt"| VMTBL["Host zvisor_vms.inc"]
       VMDTS -->|"Sysbuild DTS_SOURCE"| GBUILD["Guest Build (zvisor_vm_arm64)"]
       GBUILD -->|"zvisor_bind_sysbuild_guests"| HLINK["Host Link (Embedded)"]
       EXT["External Binary"] -->|"zvisor_add_image / zvisor_bind_vm"| HLINK
       STAND["Standalone Guest Build"] -->|"zvisor_vm_image_set()"| RUN["Runtime Load"]
       VMTBL --> HLINK
       HLINK --> RUN

Any unmodified Zephyr application can run as a guest on the :zephyr:board:`zvisor_vm_arm64` board.
When built together with the host via Sysbuild, :cmake:command:`zvisor_sysbuild_add_guest` passes
the host-generated VM devicetree to the guest automatically through ``DTS_SOURCE``. Register guest
images in :file:`sysbuild.cmake`:

.. code-block:: cmake

   include(zvisor_sysbuild)

   zvisor_sysbuild_add_guest(
     APPLICATION guest0
     SOURCE_DIR ${APP_DIR}/guest
     BOARD zvisor_vm_arm64
     VM_IDS 0
   )

Embed and bind them in the host :file:`CMakeLists.txt`:

.. code-block:: cmake

   include(zvisor)
   zvisor_bind_sysbuild_guests(TARGET app)

Virtual machines with identical hardware descriptions can share a single embedded image by listing
multiple IDs in ``VM_IDS``. External binaries can be embedded directly with
:cmake:command:`zvisor_add_image` and :cmake:command:`zvisor_bind_vm`, or built independently with a
guest devicetree overlay on :zephyr:board:`zvisor_vm_arm64` and loaded or updated at runtime
through :c:func:`zvisor_vm_image_set` without calling :cmake:command:`zvisor_bind_vm`.

Limitations
***********

* **No SMMU/IOMMU**: Do not assign bus-master DMA devices to untrusted virtual machines.
* **Shared microarchitecture**: ZVisor does not yet implement cache coloring or memory bus
  throttling; reserve a dedicated host CPU (:c:func:`zvisor_host_cpu_mask_get`) when host threads
  run alongside timing-sensitive guests.
* **Assigned peripherals**: Passthrough MMIO regions must be whole translation pages. Stopping or
  faulting a VM masks its interrupts without resetting the hardware, leaving peripheral safe state,
  shared clock/reset/power domains, and firmware-safe ``/reserved-memory`` placement to system
  integration.
* **Shared memory and external images**: Shared memory persists across resets without protocol
  checks, and external image authentication or rollback protection belongs to the host application.

API Reference
*************

.. doxygengroup:: zvisor
