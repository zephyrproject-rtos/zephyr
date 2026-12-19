.. SPDX-License-Identifier: Apache-2.0

CBS accounting prototype (RFC)
##############################

The unit tests compile the same soft Constant Bandwidth Server (CBS)
accounting code used by the experimental scheduler. The scheduler requires
CONFIG_SCHED_CBS and is disabled by default.

Scheduler experiment
********************

On uniprocessor x86-64, create a preemptible thread with K_FOREVER, call
z_cbs_configure() once before starting it, and keep its priority fixed.
Budget Q and period P use hardware cycles with 0 < Q <= P. This internal
interface is for kernel experiments. There is no admission control or
guarantee that a thread will meet an application deadline.

Static priority wins. At equal priority ordinary threads precede reserved
threads, so use a separate priority for servers to avoid starvation.
Ordinary threads retain their existing EDF order. Active reservations use
64-bit absolute deadlines, including when overdue. Comparing these directly
avoids collapsing overdue deadlines or depending on the 32-bit EDF horizon.
The normal deadline setters do not control the order of active reservations.

Dispatch arms a single CPU timeout. Expiration is processed at the
outermost interrupt return, so a delayed multi-tick announcement cannot
repeatedly rearm the same timeout. Switch-out charges elapsed cycles,
including interrupt time, and preserves unused service. Blocking ends the
active interval. On wakeup the server retains its budget and deadline unless
its deadline passed or its residual bandwidth reaches Q/P. In either case
it receives Q and a new deadline P cycles from activation.

Exhaustion advances the deadline by P for each consumed budget and charges
any excess against the next budget. The thread may continue if it still
ranks first. Tick rounding, interrupt latency and scheduler locks can delay
preemption. Clock regression or arithmetic overflow disables the affected
reservation. The enabled build adds accounting state to each thread and
work on scheduler paths. Latency and memory costs still need measurement.

The scheduler tests cover budget-driven dispatch, block and wakeup,
higher-priority preemption, explicit yield with the scheduler locked, and
deadline ordering. Run them with time
slicing disabled on both queue backends::

   west twister -T tests/kernel/sched/cbs -p qemu_x86_64

Run the Zephyr unit tests with::

   west twister -T tests/unit/cbs_accounting

For standalone host checks, run from the repository root::

   cc -std=c11 -Wall -Wextra -Werror -pedantic -DCBS_HOST_TEST \
      -fsanitize=undefined -fno-sanitize-recover=all -Iinclude -Ikernel/include \
      kernel/cbs_accounting.c tests/unit/cbs_accounting/main.c -o cbs-test
   ./cbs-test

Prior work: Alex Paschoaletto and SoftCPS-ISEP, issue #78000 and PR #83601.
This is independently implemented accounting, not a replacement for the
previous workqueue implementation. The main design goal is to avoid adding
unconditional calls to the context-switch hot path.
