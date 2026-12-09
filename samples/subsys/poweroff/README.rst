.. zephyr:code-sample:: poweroff
   :name: System poweroff with RTC and GPIO wakeup
   :relevant-api: sys_poweroff rtc_interface gpio_interface wuc_interface

   Power off a system and wake it with an RTC alarm or GPIO.

Overview
********

This sample configures the available RTC alarm and GPIO button wakeup sources,
then automatically calls :c:func:`sys_poweroff`. The system restarts when the
RTC alarm expires after ten seconds or when the button is pressed, then repeats
the poweroff cycle.

Wakeup routing is platform-specific and is described by the board
devicetree. If the RTC node has a ``wakeup-ctrls`` property and
:kconfig:option:`CONFIG_WUC` is enabled, the sample enables that wakeup
source after programming the alarm. The GPIO driver configures its wakeup
path when ``GPIO_INT_WAKEUP`` is requested.

Requirements
************

The board must provide:

* support for :c:func:`sys_poweroff`
* at least one of:

  * an ``rtc`` devicetree alias with RTC alarm support
  * an ``sw0`` devicetree alias using a GPIO controller capable of
    ``GPIO_INT_WAKEUP``

* platform-specific routing for each enabled wakeup source

Building and Running
********************

Build and flash the sample, replacing ``<board>`` with a supported board:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/poweroff
   :board: <board>
   :goals: build flash
   :compact:

Sample Output
*************

.. code-block:: console

   System poweroff sample
   RTC wake alarm armed for 10 seconds.
   GPIO is set as wakeup source, click to wake!
   Powering off; RTC or button will restart the system.

After the RTC expires or the button is pressed, the system boots again.
