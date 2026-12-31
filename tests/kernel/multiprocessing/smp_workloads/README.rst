.. SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
.. SPDX-License-Identifier: Apache-2.0

SMP scheduling workloads
########################

Run the same workloads on four scheduler images: shared (A), stock with
``CONFIG_SCHED_CPU_MASK_PIN_ONLY`` (B), CPU-owned queues with the same
pinning and no load balance (C), and CPU-owned queues with balance (D).
B × C isolates who writes each run queue when every worker is bound to
one CPU. A × D keeps unrestricted affinity. Each case checks 32 rounds
independently. No case assumes a preferred CPU for an unrestricted
thread, a particular migration count, or a timing advantage for either
scheduler.

.. code-block:: console

   west twister -T tests/kernel/multiprocessing/smp_workloads \
     -p qemu_cortex_a53/qemu_cortex_a53/smp \
     -p qemu_riscv64/qemu_virt_riscv64/smp -p qemu_x86_64

The two-CPU configurations run on all three platforms. The Arm configurations
also exercise four CPUs. Each image reserves 256 KiB per CPU for private data.

* Local and remote semaphore handoffs check the CPU of the recipient.
  Rotating affinity moves the same worker to the next CPU between handoffs.
* Two equal-priority cooperative threads on CPU 0 check that yielding
  alternates execution. A sample covers 64 pairs of yields.
* A cooperative worker per CPU waits at a bounded rendezvous. No
  participant may leave until all CPUs have arrived. PIN_ONLY images pin
  worker *i* to CPU *i*; otherwise those workers are eligible on every CPU.
* Workers update disjoint 4, 32, or 256 KiB regions at 64-byte intervals.
  After joining, the caller checks every touched word. These tests verify
  state across wakeups, not cache hit rates.
* Integer workloads check a recurrence against its closed form. The balanced
  case uses one worker per CPU. The asymmetric case uses twice as many
  workers, with one doing eight times the work of each other worker.
* Each multicast waits for an acknowledgment from every other CPU before
  reusing the IPI work item.

The reported peak is diagnostic. Handoff and parallel samples include
signaling and completion; rotating affinity also includes suspension,
repinning and resumption. Emulated cycle counts are not hardware benchmarks.
