.. zephyr:code-sample:: usb-uhc-lifecycle
   :name: UHC optional lifecycle hooks
   :relevant-api: uhc_interface

   Smoke-test optional UHC lifecycle wrappers on ``native_sim``.

Overview
********

Controller-neutral smoke check on the **virtual** UHC: it runs the public lifecycle
wrappers when the HCD has **no** optional hooks (successful no-ops or
:c:macro:`-ENOTSUP` for addressing). It does **not** demonstrate root split reset
or xHCI hardware paths; those are covered by ``tests/drivers/usb/uhc_api`` using
the lifecycle mock HCD.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/usb/uhc_lifecycle
   :board: native_sim
   :goals: build run
   :compact:
