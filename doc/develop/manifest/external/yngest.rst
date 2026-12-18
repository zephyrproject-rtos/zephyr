.. _external_module_yngest:

yngest
######

Introduction
************

`yngest`_ is a service that connects devices to the software and database of
a connected product. The yngest Zephyr module is its device side. It gives
every device its own identity: an ECDSA P-256 key made with PSA Crypto
(persistent, sign only, not exportable), enrolled once with a one-time claim
code. The TLS stack signs through the PSA key id
(``TLS_CREDENTIAL_PRIVATE_KEY_PSA``), so the private key never appears in
application memory.

On every wake the module sets the clock with SNTP, connects over MQTT with
mutual TLS, syncs a device twin (desired and reported state), and sends
readings that stay in flash until the server acknowledged them. It renews
its certificate with a new key before it expires and can recover after the
certificate expired while the device was off.

The module is licensed under the Apache License 2.0; the samples are CC0 1.0.

Usage with Zephyr
*****************

The module needs Zephyr 4.5 or newer. Add it to your :file:`west.yml`:

.. code-block:: yaml

   manifest:
     projects:
       - name: yngest-zephyr
         url: https://github.com/yngest-hq/yngest-zephyr
         revision: v0.1.0
         path: modules/lib/yngest

Then run ``west update`` and enable the module in :file:`prj.conf` with
``CONFIG_YNGEST=y``, together with settings on NVS and a network.
The repository can also be used as a west manifest of its own, with only the
modules its samples need:

.. code-block:: console

   west init -m https://github.com/yngest-hq/yngest-zephyr --mr v0.1.0 yngest-workspace
   cd yngest-workspace
   west update

The ``led_twin`` sample switches the board LED from the device twin and
sends a reading when the button is pressed. It builds for ``native_sim``,
``nrf7002dk/nrf5340/cpuapp``, ``esp32s3_devkitc/esp32s3/procpu`` and
``esp32_devkitc/esp32/procpu``:

.. code-block:: console

   west build -b esp32_devkitc/esp32/procpu yngest-zephyr/samples/led_twin

Reference
*********

- `yngest Zephyr module`_
- `yngest`_
- `Tutorial: Zephyr on an ESP32`_

.. _yngest: https://yngest.com
.. _yngest Zephyr module: https://github.com/yngest-hq/yngest-zephyr
.. _Tutorial\: Zephyr on an ESP32: https://yngest.com/tutorials/zephyr-esp32-agent-led-passkey/
