.. zephyr:board:: intel_adsp_iss

Overview
********

This board runs Zephyr on the Cadence instruction-set simulator using an
Intel audio DSP core configuration. It models the processor, not the complete
Intel ACE platform. All profiles share the runtime, simulator runner, and
application RAM layout:

.. list-table:: Core profiles
   :header-rows: 1

   * - Board target
     - DSP extension
     - Reset address
     - Vector base
   * - ``intel_adsp_iss/ace20_lnl_iss``
     - HiFi4
     - ``0x1ff80000``
     - ``0x1ff80800``
   * - ``intel_adsp_iss/ace30_ptl_iss``
     - HiFi4
     - ``0xfe000000``
     - ``0xfe000400``
   * - ``intel_adsp_iss/ace40_nvl_iss``
     - HiFi5
     - ``0xfe000000``
     - ``0xfe000400``

The board uses the Xtensa reset and exception vectors, core timer, and
simulator console. Application code and data reside in flat, uncached system
memory supplied by the simulator. No ACE peripherals, power controllers,
firmware manifest, or signing step are required.

Reset and vector addresses come from the selected compiler core's generated
headers. Each profile supplies a boot-memory region that bounds both sections
and their nearby exception helpers, independently of local instruction RAM.
HiFi save-area size and alignment also come from the generated core headers,
using Zephyr's existing eager or lazy CP1 context handling.

ACE30 and ACE40 have MMU hardware, but this runtime intentionally uses its
reset-time flat mappings with executable, uncached attributes. It does not
enable :kconfig:option:`CONFIG_XTENSA_MMU`, page tables, or userspace.
This is not a production memory-protection configuration.

Building
********

Configure the Cadence ``xt-clang`` toolchain and select the matching processor
configuration in both the compiler and simulator environment, then build.
For example, with the LNL-compatible HiFi4 core selected:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: intel_adsp_iss/ace20_lnl_iss
   :gen-args: -DZEPHYR_TOOLCHAIN_VARIANT=xt-clang
   :goals: build

Select the ACE30 or ACE40 board target instead when using its corresponding
core configuration. The profiles select HiFi4 or HiFi5 according to the actual
core, not assumptions inherited from the production platform's SoC series.
Build-time checks reject mismatched reset addresses, cache geometry, MMU,
or HiFi capabilities. Neither SMP nor full MMU management is supported.
Only the Cadence ``xt-clang`` toolchain is advertised; these targets do not
validate ACE platform drivers, ACEFS, real hardware, or Zephyr SDK execution.

Running
*******

With ``xt-run`` and the matching core configuration available, run the image:

.. code-block:: console

   west build -d build -t run

The simulator starts at the configured reset vector. Do not use ``--noreset``:
the image contains its own complete reset and C startup path.

The run target propagates the target exit status and imposes a simulated
cycle limit. Override ``XTENSA_SIMULATOR`` to select another executable,
``XTENSA_SIMULATOR_CYCLE_LIMIT`` to change the cycle budget, or pass a CMake
list of additional options through ``XTENSA_SIMULATOR_FLAGS``. Compilation
does not require the simulator executable.

Ztest applications default to :kconfig:option:`CONFIG_ZTEST_XTENSA_SIM_EXIT`,
which exits after the complete report and log flush: zero means success and
one means a test failed. Fatal exceptions also terminate the simulator with
a failure status. This option is unavailable for shell-driven or repeating
test execution. Non-ztest applications such as ``hello_world`` normally idle
after returning from ``main()``; reaching the cycle limit is not a successful
test verdict.

Twister uses the custom-emulator integration:

.. code-block:: console

   command -v xt-run &&
   west twister -p intel_adsp_iss/ace20_lnl_iss \
     -T tests/arch/xtensa/save_restore_hifi --inline-logs

The HiFi save and restore suite covers CP1 register preservation between
threads under both eager and lazy HiFi sharing. Repeat it with the matching
core selected for each profile. Twister also imposes its usual wall-clock
test timeout, which the board scales because the simulator is slower than
real time. Ensure the report records executed cases: without an available
simulator, Twister can fall back to build-only operation.
