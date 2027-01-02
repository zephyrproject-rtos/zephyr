.. zephyr:code-sample:: testusb-app
   :name: USB device testing application
   :relevant-api: usbd_api

   Test USB device drivers using a loopback function.

This sample implements a loopback function that can be used
to test USB device drivers and the device stack connected to a Linux host
and has a similar interface to "Gadget Zero" of the Linux kernel.
The userspace tool ``testusb`` is needed to start the tests.

Building and flashing
*********************

Follow the general procedure for building and flashing Zephyr device.

By default the sample is built with the Zephyr sample VID/PID. The Linux
``usbtest`` driver only runs its full test set against the "Gadget Zero"
VID/PID ``0525:a4a0``, which can be selected with the ``GADGET_ZERO`` CMake
option:

.. code-block:: console

   $ west build -b <board> samples/subsys/usb/testusb -- -DGADGET_ZERO=y

Testing
*******

To run USB tests:

#. Load the ``usbtest`` Linux kernel module on the Linux Host.

   .. code-block:: console

      $ sudo modprobe usbtest

   By checking the kernel diagnostic messages, you should see that the ``usbtest``
   module has claimed the device:

   .. code-block:: console

      [106833.108137] usb 1-3: new full-speed USB device number 76 using xhci_hcd
      [106833.238213] usb 1-3: New USB device found, idVendor=0525, idProduct=a4a0, bcdDevice= 4.05
      [106833.238232] usb 1-3: New USB device strings: Mfr=1, Product=2, SerialNumber=3
      [106833.238239] usb 1-3: Product: Gadget Zero
      [106833.238243] usb 1-3: Manufacturer: Linux Foundation
      [106833.238248] usb 1-3: SerialNumber: 2032205153504D472038303038303237
      [106833.243624] usbtest 1-3:1.0: Linux gadget zero
      [106833.243634] usbtest 1-3:1.0: full-speed {control in/out bulk-in bulk-out int-in int-out} tests (+alt)

   .. note::
     The kernel diagnostic messages can be displayed using a command such as
     ``journalctl -k -n 20`` or ``dmesg`` (these commands may need to be
     executed as root - e.g., ``sudo dmesg``).

   The first line of the diagnostic messages above contains two important
   pieces of information that will be needed later on:

     * The USB bus number: ``1`` in ``usb 1-3: [...]``

     * The device under testing (DUT)'s USB device number: ``76`` in ``USB device number 76``

#. Use the ``testusb`` tool in ``linux/tools/usb`` inside Linux kernel source directory
   to start the tests. The source is also available on GitHub:
   `tools/usb/testusb.c <https://github.com/torvalds/linux/blob/master/tools/usb/testusb.c>`_.

   .. code-block:: console

      $ sudo ./testusb -v 512 -D /dev/bus/usb/001/076
      full speed      /dev/bus/usb/001/076    0
      /dev/bus/usb/001/076 test 0,    0.000010 secs
      /dev/bus/usb/001/076 test 1,    1.039297 secs
      /dev/bus/usb/001/076 test 2,    1.054755 secs
      /dev/bus/usb/001/076 test 3,    0.575401 secs
      /dev/bus/usb/001/076 test 4,    0.571730 secs
      /dev/bus/usb/001/076 test 5,   33.282205 secs
      /dev/bus/usb/001/076 test 6,   34.029722 secs
      /dev/bus/usb/001/076 test 7,   17.133933 secs
      /dev/bus/usb/001/076 test 8,   17.715086 secs
      /dev/bus/usb/001/076 test 9,    7.189660 secs
      /dev/bus/usb/001/076 test 10,    8.462184 secs
      /dev/bus/usb/001/076 test 11,    4.349769 secs
      /dev/bus/usb/001/076 test 12,    4.118168 secs
      /dev/bus/usb/001/076 test 13,    5.911646 secs
      /dev/bus/usb/001/076 test 14,    1.315629 secs
      /dev/bus/usb/001/076 test 17,    1.108033 secs
      /dev/bus/usb/001/076 test 18,    1.063543 secs
      /dev/bus/usb/001/076 test 19,    1.121359 secs
      /dev/bus/usb/001/076 test 20,    1.069829 secs
      /dev/bus/usb/001/076 test 21,    1.436761 secs
      /dev/bus/usb/001/076 test 24,   31.793938 secs
      /dev/bus/usb/001/076 test 25,   16.000571 secs
      /dev/bus/usb/001/076 test 26,   16.000311 secs
      /dev/bus/usb/001/076 test 27,   32.862107 secs
      /dev/bus/usb/001/076 test 28,   33.470084 secs
      /dev/bus/usb/001/076 test 29,    1.949330 secs

   .. note::
      In this command, replace ``001`` and ``076`` with the USB bus number and
      DUT's device number, respectively, as found in the debugging messages on
      your host. Do not forget to pad with zeros.
