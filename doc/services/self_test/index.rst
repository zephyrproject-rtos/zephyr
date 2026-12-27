.. _self_test:

Self-Test
#########

Overview
********

The self-test subsystem runs tests of the hardware and of the firmware image, at
boot and while the application runs. It keeps the result of every test, and it
brings the system to a safe state when a critical test fails.

It does not contain any tests. They come from the application or from a test
library, such as the one a chip vendor provides.

.. note::

   The API is :ref:`experimental <api_lifecycle_experimental>` and may still change.

Registering a test
******************

A test is a function that returns 0 if it found no fault and a negative errno
if it did. Register it with :c:macro:`SELF_TEST_DEFINE`:

.. code-block:: c

   #include <zephyr/safety/self_test.h>

   static int flash_run(const struct self_test_context *ctx)
   {
           return my_flash_crc_ok() ? 0 : -EIO;
   }

   SELF_TEST_DEFINE(flash_crc, SELF_TEST_CAT_FLASH, SELF_TEST_LEVEL_POST_KERNEL, 10,
                    SELF_TEST_FLAG_BOOT_OK | SELF_TEST_FLAG_RUNTIME_OK |
                    SELF_TEST_FLAG_CRITICAL,
                    flash_run, "Checksum over the image");

This test runs at boot, can run again later, and leads to the safe state if it
fails. :c:macro:`SELF_TEST_DEFINE_EX` also takes a pointer for the test and a
time budget.

When boot tests run
*******************

A test with :c:macro:`SELF_TEST_FLAG_BOOT_OK` runs at the init level it is
registered for, lowest priority number first.

.. list-table::
   :header-rows: 1

   * - Level
     - Logging and timing
     - Notes
   * - ``EARLY``
     - No
     - Needs :kconfig:option:`CONFIG_SELF_TEST_EARLY_TESTS`. A failure prints
       nothing.
   * - ``PRE_KERNEL_1``
     - No
     - The system timer is not running yet. A failure prints nothing.
   * - ``PRE_KERNEL_2``
     - Yes
     - The first level where a failure is logged.
   * - ``POST_KERNEL``
     - Yes
     - Kernel services work. Interrupts and other threads can now run in the
       middle of a test.
   * - ``APPLICATION``
     - Yes
     - Drivers are ready.

All of this is before ``main()``, and before Zephyr starts the other CPU cores.
:c:func:`self_test_boot_passed` tells the application whether every critical boot
test passed.

Tests before the C runtime
==========================

On Cortex-M, :kconfig:option:`CONFIG_SELF_TEST_STARTUP_HOOK` makes the reset code
call :c:func:`self_test_startup_hook` before ``.bss`` is cleared and ``.data`` is
copied. The application runs its tests there and hands over the results with
:c:macro:`SELF_TEST_STARTUP_REPORT`.

Treat every failure here as critical. There is no kernel, driver or log yet that could
deal with it. Put the outputs in their safe state with direct register writes and
return an error. The reset code then stays in an endless loop with interrupts masked,
and Zephyr does not start. A running watchdog still resets the device, and the tests
run again.

Only if the product can justify running with the fault, report it and return 0. It is
then acted on at the level given to :c:macro:`SELF_TEST_STARTUP_DEFINE`.

If the CPU itself is faulty, no software can be relied on to switch the outputs.
The hardware has to keep them safe, during a reset too.

Running tests later
*******************

The application decides when to run tests again. There is no scheduler. Call
:c:func:`self_test_run`, :c:func:`self_test_run_by_name` or
:c:func:`self_test_run_category` from a thread. Only tests with
:c:macro:`SELF_TEST_FLAG_RUNTIME_OK` run; the others are skipped. A test
marked :c:macro:`SELF_TEST_FLAG_DESTRUCTIVE` also needs
:c:macro:`SELF_TEST_OPT_ALLOW_DESTRUCTIVE`, and never runs as part of a category.
A category sweep counts the tests it skips as not run.

These calls return ``-EAGAIN`` until the system timer runs, early in
``PRE_KERNEL_2``.

The return value says whether the call was valid. What the test found is in the
result.

Each result has a counter,
:c:member:`self_test_result_record.run_counter`. It goes up with every finished
run, so another thread can tell a new pass from the last one. It starts at 0 on
each boot.

To be told about every finished run, passed or failed, register a completion hook
with :c:macro:`SELF_TEST_COMPLETION_HOOK_DEFINE`. A skipped run does not call it
and does not count.

When a test fails
*****************

These steps follow in this order:

#. The failure record is written, for a test with
   :c:macro:`SELF_TEST_FLAG_CRITICAL`. See `The failure record`_.
#. The result is stored.
#. The completion hooks run. A hook that only cares about failures checks
   :c:member:`self_test_result_record.result`.

Two more steps follow for a test with :c:macro:`SELF_TEST_FLAG_CRITICAL`:

4. :c:func:`self_test_safe_state` runs and returns what to do next: halt, reset
   or continue. The application can provide its own version of this function.
#. The subsystem does that. It refuses to continue, and halts instead, if
   :kconfig:option:`CONFIG_SELF_TEST_STRICT_CRITICAL` is set, which is the
   default.

What an integrator has to know
******************************

How long a test may take
========================

The subsystem measures each test with the cycle counter. If that counter has 32
bits, the time is only right for a test that ends before the counter has gone
all the way round. After that, the time comes out too low and a test can pass
its budget by mistake.

The limit is 2\ :sup:`32` divided by the rate of the system timer,
:kconfig:option:`CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC`:

.. list-table::
   :header-rows: 1

   * - Timer rate
     - Longest test
   * - 16 MHz
     - 268 s
   * - 60 MHz
     - 71 s
   * - 480 MHz
     - 8.9 s
   * - 1 GHz
     - 4.2 s

There is no such limit in practice with a 64-bit counter. To find out which one a
build uses, look for ``CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER`` in its
:file:`.config` file. The timer driver sets it. The Cortex-M SysTick driver does
so by default above 60 MHz.

Four more things about time:

* The budget is checked after the test has returned. It does not stop a test that
  hangs. Use a hardware :ref:`watchdog <watchdog_api>` for that.
* Going over the budget is recorded and logged. It counts as a failure only with
  :kconfig:option:`CONFIG_SELF_TEST_BUDGET_FAILS`.
* The time includes interrupts and other threads that ran in the middle.
* Nothing is measured at ``EARLY`` and ``PRE_KERNEL_1``. The duration is then 0.

Which stack a test uses
=======================

A test has no stack of its own. The hooks and the safe-state handler use the same
stack as the test:

* At ``EARLY``, ``PRE_KERNEL_1`` and ``PRE_KERNEL_2`` it is the interrupt stack.
  Its size is :kconfig:option:`CONFIG_ISR_STACK_SIZE`.
* At ``POST_KERNEL`` and ``APPLICATION`` it is the stack of the main thread. Its
  size is :kconfig:option:`CONFIG_MAIN_STACK_SIZE`.
* Later, it is the stack of the thread that starts the test.

Make each one large enough for the test that needs the most. A RAM test must not
overwrite the stack it runs on.

Tests that must not be interrupted
==================================

Two tests never run at the same time. Interrupts and other threads do run in the
middle of a test, unless it asks for more:

* :c:macro:`SELF_TEST_FLAG_IRQ_LOCK` locks interrupts for the whole test. It is
  for short tests, and it needs a time budget.
* A test that is long, or that sleeps, calls :c:func:`k_irq_lock` itself for the
  part that needs it.

Every interrupt waits until the lock is released. Keep it well below one system
tick, or the system time can fall behind.

The lock does not stop :ref:`zero-latency interrupts <zlis>`, DMA or other CPU
cores. A CPU test also checks only the core it runs on.

:c:type:`self_test_fn` has the rules for a test that runs with interrupts locked.

Interrupt handlers
==================

A test cannot be started from an interrupt handler, because the test, the hooks
and the safe-state handler may all block. The call returns ``-EWOULDBLOCK``,
which has the same value as ``-EAGAIN``. Wake a thread or submit a work item
instead.

Results can be read from an interrupt handler, with
:c:func:`self_test_get_result`, :c:func:`self_test_get_summary` and
:c:func:`self_test_boot_passed`. A zero-latency interrupt must not call them.

Waiting for another test
========================

This is about builds with threads. The subsystem also works without them
(:kconfig:option:`CONFIG_MULTITHREADING` off).

A thread that starts a test waits, without a time limit, until the test that is
running has finished. That includes its hooks and the safe-state handler.
A thread with a deadline should not start tests while another thread runs long
ones.

A hook or the safe-state handler cannot start a test. The call returns
``-EALREADY``.

Tests that crash the CPU
========================

A test of faulty memory can crash the CPU instead of returning an error. The
hooks and the safe-state handler do not run then. The kernel calls
:c:func:`k_sys_fatal_error_handler`, which halts the system by default.

If the product has to switch something off, define that function too, and switch
off the same output there. The advice in `The safe output`_ applies to both.

If a test hangs, nothing is called at all. Only a watchdog can end that.

The failure record
==================

The subsystem writes down which critical test it is about to run. It erases the
record if the test passes, and adds the error code if it fails. The next boot
logs what is left at ``PRE_KERNEL_2`` and then erases it:

* An error means that the test failed.
* A warning means that the boot ended while the test was running. The test
  crashed or hung, or the reset had another cause. A watchdog test that resets
  the board on purpose is reported like this too.

Do not rely on it as a fault history:

* It holds one test, the latest critical one that did not pass.
* It is in RAM that Zephyr does not clear at start-up. It is lost when the power
  goes, and when something else writes to that memory: a bootloader, a RAM test
  or the start-up code of the chip. On the MCXA156, for example, each reset
  clears the first 8 KiB of RAM. Try it on your board.
* If the CPU has a data cache, turn on :kconfig:option:`CONFIG_CACHE_MANAGEMENT`.
  Without it, the record can still be in the cache when the reset comes.
* It is only logged by a boot that gets as far as ``PRE_KERNEL_2``. If a test
  fails at ``EARLY`` or ``PRE_KERNEL_1`` on every boot, nothing is ever printed.
  Use a completion hook to signal that, for example by writing the registers of
  a pin.
* It points to a test in the firmware that wrote it. After an update it can be
  dropped, or name the wrong test.
* There is no function to read it. A debugger can read
  ``z_self_test_failure``.

To keep failures for longer, store them from a completion hook. A hook may
block, but at boot the storage driver has to be ready first.

The safe output
===============

Halting stops the threads and the normal interrupts. Pins keep their level, a PWM
or a DMA transfer can go on, and zero-latency interrupts can still run. If the
product has to switch something off, the safe-state handler has to do it:

* Write the registers of the pin directly. The handler can run before any driver
  is ready.
* Start the output at its safe level, and release it only after the boot tests
  have passed. Otherwise a reset switches it on again.
* Leave the pin out of devicetree, so that no driver uses it. Other code on the
  same core can still change it. The subsystem cannot prevent that.

* The subsystem does not count resets. If the fault stays, a system that resets
  does so again and again.

The :zephyr:code-sample:`self-test-sensor-chain` sample shows such an output.

Safety standards
================

The subsystem runs tests and reports what they found. Using it does not make a
product comply with a safety standard.

A test library made for one standard is not proof for another. For example, a
library for IEC 60730 does not show that a product meets IEC 61508 or ISO 26262.
Check with the supplier of the library what it covers.

See :ref:`safety_section` for the safety work of the Zephyr project itself.

Configuration
*************

* :kconfig:option:`CONFIG_SELF_TEST`
* :kconfig:option:`CONFIG_SELF_TEST_BUDGET_FAILS`
* :kconfig:option:`CONFIG_SELF_TEST_DEFAULT_ACTION_CONTINUE`
* :kconfig:option:`CONFIG_SELF_TEST_DEFAULT_ACTION_HALT`
* :kconfig:option:`CONFIG_SELF_TEST_DEFAULT_ACTION_RESET`
* :kconfig:option:`CONFIG_SELF_TEST_EARLY_TESTS`
* :kconfig:option:`CONFIG_SELF_TEST_INIT_PRIORITY`
* :kconfig:option:`CONFIG_SELF_TEST_STARTUP_HOOK`
* :kconfig:option:`CONFIG_SELF_TEST_STRICT_CRITICAL`

API Reference
*************

.. doxygengroup:: self_test_api
