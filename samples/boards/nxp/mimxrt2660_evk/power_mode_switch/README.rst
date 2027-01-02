.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: rt2660_power_mode_switch
   :name: RT2660 power mode switch
   :relevant-api: subsys_pm_sys subsys_pm_sys_policy regulator_interface

   Wake the Cortex-M85 from Wait, Sleep and Deep Sleep with the VBAT LPTMR.

Overview
********

On the :zephyr:board:`mimxrt2660_evk`, the sample requests each state once
and returns to Run between requests. It reads the state and substate IDs
from the board's devicetree.

.. list-table::
   :header-rows: 1

   * - Mode
     - Zephyr state
     - What happens on the EVK
   * - Wait
     - Runtime idle
     - The CPU waits for an interrupt with WFI.
   * - Sleep
     - Suspend to idle, substate 0
     - CMC0 controls standby and the Run supply settings stay in effect.
   * - Deep Sleep
     - Suspend to idle, substate 1
     - The system sleep controller applies the standby supply settings.

The sample locks automatic state selection so that each call to
:c:func:`pm_state_force` controls one idle entry. The main thread sleeps
with a one-second timeout. The system timer companion programs the VBAT
LPTMR alarm and handles its wakeup route. The PM exit callback records
the selected state and checks whether the alarm interrupt is pending
before its handler runs.

The regulator profiles in :file:`app.overlay` request an 850 mV DCDC
target in Deep Sleep and keep the 0.8 V and 1.8 V LDOs in high-performance
mode. After each wakeup, the sample reads the DCDC Run target through
:c:func:`regulator_get_voltage` and compares it with the initial value.
Measure the DCDC output externally to observe the voltage during Deep Sleep.

Building and running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/boards/nxp/mimxrt2660_evk/power_mode_switch
   :board: mimxrt2660_evk/mimxrt2663/cm85
   :goals: build flash
   :compact:

Open the EVK debug console at 115200 baud, 8 data bits, no parity and one
stop bit. Reset the board to repeat the sequence.

Sample output
*************

.. code-block:: console

   Run -> Wait
   Wait -> Run, VBAT LPTMR pending, DCDC 900000 uV
   Run -> Sleep
   Sleep -> Run, VBAT LPTMR pending, DCDC 900000 uV
   Run -> Deep Sleep
   Deep Sleep -> Run, VBAT LPTMR pending, DCDC 900000 uV
   Power mode switch complete
