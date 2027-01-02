Qorvo DW3110 raw UWB driver (experimental)
==========================================

This driver exposes blocking configure, transmit, receive and information
operations through a device-specific API. It supports DW3110 C0 silicon,
raw HRP-UWB frames with hardware FCS, and actual 40-bit hardware timestamps.
It is not an IEEE 802.15.4 networking implementation. Ranging protocols,
calibration policy and RF settings remain application responsibilities.

The vendor HAL is single-instance. The application must serialize complete
multi-frame exchanges. The driver serializes individual calls, uses a GPIO
interrupt and bounded waits, and keeps SPI operations in thread context.

External HAL (proposed integration, not in the manifest)
--------------------------------------------------------

The driver uses the existing Zephyr external-module mechanism. The DW3xxx
08.02.02 silicon HAL is not included in this repository. Its licence restricts
use to Qorvo devices and must remain intact. Acceptance of that dependency
and of the device-specific API by upstream maintainers is outstanding.

For local testing, use the source snapshot from
`glaz-modules commit 3f987eabcc91f180c02b163b37858abf875b491e
<https://github.com/abluethinginthecloud/glaz-modules/tree/3f987eabcc91f180c02b163b37858abf875b491e/fw/third_party/qorvo-dw3xxx>`_.
It contains the selected, unmodified files from
`br101/zephyr-dw3000-decadriver d78557b56d1b34ca4b0025dc5af815b3c179d89a
<https://github.com/br101/zephyr-dw3000-decadriver/tree/d78557b56d1b34ca4b0025dc5af815b3c179d89a>`_.
Keep all original copyright and licence notices.

Copy the snapshot to a separate directory outside Zephyr and add this
``zephyr/module.yml`` to that copy:

.. code-block:: yaml

   name: hal_qorvo
   build:
     cmake-ext: true
     kconfig-ext: true

Pass its absolute path via ``-DEXTRA_ZEPHYR_MODULES=<path-to-hal_qorvo>``.
The integration under ``modules/hal_qorvo`` builds only the DW3000 silicon
implementation and compatibility layer.

Verification
------------

The build-only test at ``tests/drivers/uwb/dw3110`` uses the nRF54L15 DK
expansion SPI controller. Its devicetree is for compile testing only,
not a verified hardware wiring recommendation. Run the test with the
external module installed in the west workspace. It does not transmit RF.
Use the existing Glaz BIG initiator and responder in a separate application
workspace for actual radio validation, adapting the public header include
to ``<zephyr/drivers/uwb/dw3110.h>`` and avoiding the duplicate out-of-tree
driver and binding from the Glaz support module.

The Glaz Big reference firmware has been exercised on development
hardware using nRF Connect SDK. The upstream integration requires
validation with the external HAL.
