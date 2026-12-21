.. _external_module_libpeer:

libpeer
#######

Introduction
************

libpeer is a lightweight and OS-agnostic WebRTC library targeted at
embedded devices. It allows easy and secure peer to peer communication
between an embedded target and any WebRTC-compliant client, such as a
web browser, with no additional configuration on the client side.

The Zephyr integration currently supports WebRTC datachannels.

libpeer is licensed under the MIT license.


Usage with Zephyr
*****************

To use libpeer with Zephyr, add this to your ``west.yaml`` and run
``west update``:

.. code-block:: yaml

   manifest:
     projects:
       - name: libpeer
         url: https://github.com/r-c-n/libpeer
         revision: zephyr
         submodules:
           - path: third_party/cJSON

Then add this to your ``prj.conf``:

.. code-block:: cfg

     CONFIG_LIBPEER=y

along with the appropriate networking and library settings (MQTT, PSA,
Mbedtls). See ``zephyr/samples/webrtc_datachannel`` for reference.


Reference
*********

.. target-notes::

.. _libpeer:
   https://github.com/r-c-n/libpeer
