.. zephyr:code-sample:: ble_peripheral_cps
   :name: Cycling Power Service (CPS) Peripheral
   :relevant-api: bt_gatt bluetooth

   Expose a Cycling Power Service (CPS) GATT Service.

Overview
********

Similar to the :zephyr:code-sample:`ble_peripheral_csc` sample, except that this
application specifically exposes the CPS (Cycling Power Service) GATT Service,
as used by bicycle power meters.

The sample simulates a left crank power meter. Once per second it notifies the
Cycling Power Measurement characteristic with an instantaneous power sweeping
between 180 W and 220 W, and with crank revolution data corresponding to a
cadence of about 90 rpm.

The optional Cycling Power Control Point is not exposed, because none of the
features which require it (such as offset compensation) are supported.

Requirements
************

* BlueZ running on the host, or
* A board with Bluetooth LE support

Building and Running
********************

Build and flash the sample as follows, replacing ``<board>`` with your target board:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/peripheral_cps
   :board: <board>
   :goals: build flash
   :compact:

After flashing, pair the device as a power sensor from a cycling computer or a
sports watch, or use a Bluetooth scanner app (e.g. nRF Connect) to connect to the
device and subscribe to the Cycling Power Measurement characteristic.
