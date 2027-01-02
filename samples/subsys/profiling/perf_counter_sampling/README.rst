.. zephyr:code-sample:: perf_counter_sampling
   :name: PMU PC sampling
   :relevant-api: perf_counter_sampling

   Sample the program counter from a PMU counter overflow and export the result.

Overview
********

This sample programs an ARM64 PMUv3 event counter to overflow at a fixed rate,
records the interrupted program counter on each overflow into per-CPU ring
buffers, and after a few seconds prints aggregate statistics and a ``zperf v1``
binary blob. The blob is emitted as a hexdump that
:zephyr_file:`scripts/profiling/zephyr-perf-decode.py` decodes on the host.

It relies on the ``arm,armv8-pmu`` devicetree node (the PMU overflow interrupt)
being enabled for the target, as it is on the Versal and Versal NET APU
platforms.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/profiling/perf_counter_sampling
   :board: versalnet_apu/amd_versalnet_apu/smp
   :goals: build flash
   :compact:

Capture the UART output, then decode it::

   python3 scripts/profiling/zephyr-perf-decode.py uart_capture.txt

On SMP targets, samples are captured on every online CPU.
