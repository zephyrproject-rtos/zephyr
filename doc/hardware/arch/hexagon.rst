.. _hexagon_developer_guide:

Hexagon Developer Guide
#######################

Overview
********

Zephyr runs on the Qualcomm Hexagon DSP as a guest of the Hexagon Virtual Machine (HVM)
hypervisor, described in the `Hexagon Virtual Machine Specification
<https://docs.qualcomm.com/bundle/publicresource/80-NB419-3_REV_A_Hexagin_Virtual_Machine_Specification.pdf>`_.
The kernel runs in HVM guest mode and user threads run in HVM user mode. Privileged operations,
such as interrupt control, timer programming and address translation, are HVM trap calls
wrapped in :zephyr_file:`arch/hexagon/include/hexagon_vm.h`.

The architecture code lives in :zephyr_file:`arch/hexagon`. The :zephyr:board:`qemu_hexagon`
board runs it under QEMU, and :ref:`toolchain_hexagon` describes the toolchain.

Key supported features
**********************

.. list-table::
   :header-rows: 1
   :widths: 60 40

   * - Feature
     - Status
   * - Regular interrupts (SW ISR table)
     - Y
   * - Dynamic interrupts
     - Y
   * - Nested interrupts
     - N
   * - Interrupt priorities
     - N
   * - Thread-local storage
     - Y
   * - Hardware stack protection
     - Y
   * - MMU
     - Y
   * - Userspace and hardware memory domains
     - Y, with MMU
   * - Demand paging
     - Y, with MMU
   * - HVX
     - Y
   * - Stack walk
     - Y
   * - Core dump
     - Y
   * - Timing functions
     - Y
   * - CPU idle hooks
     - Y
   * - Loadable extensions (LLEXT)
     - Y

Events and interrupts
*********************

HVM delivers events through a guest event vector table, installed at boot with the
``vmsetvec`` call (:zephyr_file:`arch/hexagon/core/hvm_event_vectors.S`). It has entries for
reset, machine check, general exception, debug, trap0 and interrupt. All interrupts share the
one interrupt entry, so there is no per-IRQ vector table and
:kconfig:option:`CONFIG_GEN_IRQ_VECTOR_TABLE` is disabled. Interrupts are dispatched from the
software ISR table.

On every event the handler in :zephyr_file:`arch/hexagon/core/event_handlers.S` saves the
caller-saved registers and the guest registers (``GELR``, ``GSR``) on the interrupted stack and
calls ``z_hexagon_event_handler()``. Event exit always asks the scheduler for the next
thread and resumes it with ``vmrte``.

The interrupt controller is the HVM virtual PIC (``qcom,hvm-pic``), driven through the
``vmintop`` call (:zephyr_file:`arch/hexagon/core/intc.c`). HVM masks an interrupt when it
delivers it, and the common handler re-enables it after the ISR returns. Interrupts 0 to 15
are per-CPU, interrupts 16 and up are shared and need both the local and the global enable.
:c:func:`irq_offload` posts a software interrupt.

System timer
************

The system timer (``qcom,hvm-timer``, :zephyr_file:`drivers/timer/hexagon_timer.c`) is a
tickless driver on the HVM ``vmtimerop`` call. It counts in UTIMER counts, the SoC QTimer
counter readable from guest and user mode without a trap, and leaves tick accounting to the
generic timer core.

The :ref:`timing functions <timing_functions>` also read UTIMER, at
:kconfig:option:`CONFIG_HEXAGON_UTIMER_HZ`. The cycle counter (``PCYCLE``) is not used, since
HVM leaves it disabled in the guest.

Idle
****

:c:func:`arch_cpu_idle` calls ``vmwait``, which returns on the next pending interrupt. With
:kconfig:option:`CONFIG_SYS_IDLE_HOOKS`, the idle entry and exit hooks run around it.

Memory management
*****************

Without :kconfig:option:`CONFIG_HEXAGON_MMU`, Zephyr runs on the boot map HVM sets up, which is
readable, writable and executable everywhere.

With :kconfig:option:`CONFIG_HEXAGON_MMU`, the kernel replaces it with an HVM page table
(:zephyr_file:`arch/hexagon/core/mmu.c`) that enforces W^X on the kernel image. KERNEL_VM is
mapped in 4 KB pages, the console and the HVM kernel image in 4 MB blocks. :c:func:`k_mem_map`
maps page frames at free KERNEL_VM addresses. The HVM kernel image stays mapped for guest mode
only, at :kconfig:option:`CONFIG_HEXAGON_H2_KERNEL_BASE`.

:c:func:`device_map` maps MMIO registers at their physical address with
:kconfig:option:`CONFIG_HEXAGON_MMU_DEVICE_MAP_DIRECT`, the default, which selects
:kconfig:option:`CONFIG_KERNEL_DIRECT_MAP`. With
:kconfig:option:`CONFIG_HEXAGON_MMU_DEVICE_MAP_VIRT` they are mapped at free KERNEL_VM addresses
instead.

:kconfig:option:`CONFIG_DEMAND_PAGING` is supported. HVM page tables have no dirty bit, so pages
are paged in read-only and the first write marks them dirty. HVM has no accessed bit either.
:kconfig:option:`CONFIG_HEXAGON_MMU_ACCESSED` emulates it by revoking access to a page when the
bit is cleared, so the next access faults and sets it again.

Userspace
*********

:kconfig:option:`CONFIG_USERSPACE` requires :kconfig:option:`CONFIG_HEXAGON_MMU`. System calls
use ``trap0``. Each user thread has a privileged stack, sized by
:kconfig:option:`CONFIG_PRIVILEGED_STACK_SIZE`, for event and system call handling.

Memory domains are implemented in hardware (:zephyr_file:`arch/hexagon/core/mem_domain.c`).
Each memory domain has its own HVM page table, taken from a pool of
:kconfig:option:`CONFIG_HEXAGON_MAX_MEM_DOMAINS`. It maps the kernel, the partitions of the domain
and the stack of the user thread running in it, and is installed on context switch. Domains share
the kernel's L2 tables and take a private one from
:kconfig:option:`CONFIG_HEXAGON_MMU_DOMAIN_L2_TABLES` for each 4 MB slot that holds a partition or
a user stack. With SMP the table maps the stacks of all user threads of the domain, so
:kconfig:option:`CONFIG_MEM_DOMAIN_ISOLATED_STACKS` is not supported. Partitions must be page
aligned. One page table entry carries the permissions for both modes, so a user partition can't
give the kernel write access the user lacks; such partitions are rejected.

Thread-local storage uses the ``UGP`` register, saved and restored on context switch.

Stack protection
****************

:kconfig:option:`CONFIG_HW_STACK_PROTECTION` uses the ``FRAMELIMIT`` register
(:zephyr_file:`arch/hexagon/core/stack_protect.c`). ``allocframe`` faults when the stack would
grow below the limit. The limit is set above the stack base, which leaves room for the frame of
the event that reports the overflow.

With :kconfig:option:`CONFIG_HW_STACK_PROTECTION` and :kconfig:option:`CONFIG_HEXAGON_MMU`, and
without :kconfig:option:`CONFIG_DEMAND_PAGING`, :kconfig:option:`CONFIG_THREAD_STACK_MEM_MAPPED`
adds guard pages around stacks. An access to a guard page is reported as a stack overflow.

HVX
***

SoCs with Hexagon Vector eXtensions select :kconfig:option:`CONFIG_CPU_HAS_HEXAGON_HVX`, and
:kconfig:option:`CONFIG_HEXAGON_HVX` lets the application use them
(:zephyr_file:`arch/hexagon/core/hvx.c`). Application sources are then built with ``-mhvx``.

The hardware has several HVX register contexts, and each thread that uses HVX gets one of its
own, so a context switch only selects the context. A thread gets a context on its first HVX
instruction, which traps. When all contexts are taken, the registers of one owner are saved to
its thread and restored the next time it uses HVX. A thread can free its context with
:c:func:`hexagon_hvx_release`. HVX in an interrupt handler is a fatal error.

Fatal errors and debugging
**************************

Fatal errors print the registers and, with
:kconfig:option:`CONFIG_ARCH_STACKWALK`, a call trace. With
:kconfig:option:`CONFIG_EXTRA_EXCEPTION_INFO`, the callee-saved registers are dumped too.

:ref:`Core dumps <coredump>` include the exception frame, threads and privileged stacks. The
Hexagon GDB stub of :zephyr_file:`scripts/coredump/coredump_gdbserver.py` serves them to a
debugger.

References
**********

- `Hexagon Virtual Machine Specification
  <https://docs.qualcomm.com/bundle/publicresource/80-NB419-3_REV_A_Hexagin_Virtual_Machine_Specification.pdf>`__
- :zephyr:board:`qemu_hexagon`
- :ref:`toolchain_hexagon`
