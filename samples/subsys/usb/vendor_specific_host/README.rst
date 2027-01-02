.. zephyr:code-sample:: usb-vendor-specific-host
   :name: Vendor-specific USB Host
   :relevant-api: usb_host_core_api

   Implement an application-defined USB Host Class for a simulated
   vendor-specific sensor device.

Overview
********

This sample demonstrates how to implement a device-specific USB Host Class
using the existing Zephyr USB Host Class framework.

The sample runs an application-defined USB Host Class on the USBHS controller
and simulates a vendor-specific sensor device on the USBFS controller of the
EK-RA8M2 or EK-RA8P1 board.

The Host performs the following sequence:

#. Request device information using Bulk OUT and Bulk IN.
#. Start a measurement using Interrupt OUT.
#. Receive a data-ready event using Interrupt IN.
#. Read simulated sensor data using Bulk OUT and Bulk IN.

Requirements
************

The sample requires:

* One of the following supported boards:

  * EK-RA8M2 (``ek_ra8m2/r7ka8m2jflcac/cm85``).
  * EK-RA8P1 (``ek_ra8p1/r7ka8p1kflcac/cm85``).

* A physical connection between the USBHS Host port and USBFS Device port.

Building and Running
********************

Build and flash the sample for EK-RA8M2:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/usb/vendor_specific_host
   :board: ek_ra8m2/r7ka8m2jflcac/cm85
   :goals: build flash
   :compact:

Alternatively, build and flash the sample for EK-RA8P1:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/usb/vendor_specific_host
   :board: ek_ra8p1/r7ka8p1kflcac/cm85
   :goals: build flash
   :compact:

Sample Output
*************

The following output is expected:

.. code-block:: console

   Vendor-specific Host Class initialized
   Vendor device bound to interface 0, probe count 1
   Device info: protocol 1.0, sensors 1
   Measurement started
   DATA_READY event received, sequence 1
   Sensor data: temperature 25.50 C, humidity 60.00 %, sample 1
   Vendor-specific sensor sample completed successfully
