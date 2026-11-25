.. zephyr:code-sample:: entropy-check
   :name: Entropy check
   :relevant-api: entropy_interface

   Exercise the entropy driver and run basic statistical checks on its output.

Overview
********

This sample checks the driver selected by the ``zephyr,entropy`` chosen node.
It is meant to validate a new or modified entropy driver on real hardware. It:

* reads entropy from a thread with sizes from 1 byte to a few KiB, covering
  odd sizes and reads larger than the driver's internal pool,
* reads entropy from interrupt context with :c:func:`entropy_get_entropy_isr`
  while a thread keeps using the driver,
* collects :kconfig:option:`CONFIG_SAMPLE_ENTROPY_CHECK_KB` KiB and computes a
  chi-square statistic of the byte distribution, the mean and the deviation of
  the ratio of ones from one half.

The pass criteria are wide on purpose, so that a working generator
practically never fails. The sample is a sanity check and not a replacement
for the statistical test suites used for certification.

Building and Running
********************

This sample outputs to the console. It can be built and executed as follows,
replacing ``<board>`` with a board that has an entropy driver, for example
``stm32mp135f_dk``:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/entropy
   :board: <board>
   :goals: build flash
   :compact:

:kconfig:option:`CONFIG_ASSERT` is enabled in this sample so that drivers can
report configuration problems, such as a too slow RNG clock.

To analyze the output with an external tool such as ``ent``, enable
:kconfig:option:`CONFIG_SAMPLE_ENTROPY_CHECK_DUMP`, which prints the collected bytes
as hexadecimal lines between ``ENTROPY DUMP BEGIN`` and ``ENTROPY DUMP END``.
Make sure that only one program reads the serial port while capturing.

Sample Output
=============

.. code-block:: console

    Entropy check on rng@54004000
    READ len=1 ret=0 time=0 ms
    ...
    READ len=4096 ret=0 time=2 ms
    ISR reads=102 last_ret=15
    STATS bytes=65536 chi_square=253.31 (255 dof) mean_x100=12749 ones_dev=0/1000
    ENTROPY CHECK PASSED
