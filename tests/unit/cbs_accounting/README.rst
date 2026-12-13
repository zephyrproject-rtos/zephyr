.. SPDX-License-Identifier: Apache-2.0

CBS accounting prototype (RFC)
##############################

This RFC isolates the soft Constant Bandwidth Server state machine in an
internal kernel component. It is not an automatic scheduling policy and is
not linked into normal kernel builds. The unit tests compile the exact
kernel source rather than a copy of the implementation.

The state machine distinguishes runnable, executing and inactive reservations.
Preemption stops charging service without replenishing the budget; blocking
ends the active reservation. Reactivation applies the soft CBS bandwidth
condition, while a late accounting event can consume multiple budgets without
losing the remainder. Timestamp and overflow errors leave state unchanged.

This first component assumes caller serialization and a monotonic 64-bit
clock. It charges the entire reported execution window, including interrupts
unless the caller accounts for them separately. A future scheduler integration
must arrange accounting at actual dispatch, deschedule and timeout boundaries,
including ISR handling, and preserve EDF ordering for overdue deadlines.
The helper for the existing EDF deadline horizon is intentionally conservative;
it must not be used to collapse distinct overdue deadlines in a ready queue.
Admission control and automatic deadline enforcement are not implemented.
No schedulability or safety guarantee is claimed.

Run the Zephyr unit tests with::

   west twister -T tests/unit/cbs_accounting

For standalone host checks, run from the repository root::

   cc -std=c11 -Wall -Wextra -Werror -pedantic -DCBS_HOST_TEST \
      -fsanitize=undefined -fno-sanitize-recover=all -Ikernel/include \
      kernel/cbs_accounting.c tests/unit/cbs_accounting/main.c -o cbs-test
   ./cbs-test

Prior work: Alex Paschoaletto and SoftCPS-ISEP, issue #78000 and PR #83601.
This is independently implemented accounting, not a replacement for the
previous workqueue implementation. The main design goal is to avoid adding
unconditional calls to the context-switch hot path.
