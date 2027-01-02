.. zephyr:code-sample:: sockets-vsock-echo
   :name: AF_VSOCK echo server
   :relevant-api: bsd_sockets

   Echo data back to the host over a virtio-vsock socket.

Overview
********

The sample listens on AF_VSOCK port 1234 and echoes back everything a client sends. It serves
several clients at once with :c:func:`zsock_poll`. AF_VSOCK connects a VM to its host without a
network interface or an IP stack; the sample runs with both disabled.

The source code for this sample application can be found at:
:zephyr_file:`samples/net/sockets/vsock_echo`.

Requirements
************

A VM with a virtio-vsock device. The board overlays describe the device on
:zephyr:board:`qemu_x86_64` (virtio-pci) and :zephyr:board:`qemu_cortex_a53` (virtio-mmio).
QEMU implements the device with vhost, so the user running QEMU needs read and write access to
``/dev/vhost-vsock`` on the host.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/net/sockets/vsock_echo
   :board: qemu_x86_64
   :goals: build
   :compact:

Add the device with a guest CID to the QEMU command line through the ``QEMU_EXTRA_FLAGS``
environment variable, which is read when the build is configured, for example
``-device vhost-vsock-pci,guest-cid=3`` on ``qemu_x86_64`` or
``-device vhost-vsock-device,guest-cid=3,bus=virtio-mmio-bus.5`` on ``qemu_cortex_a53``:

.. code-block:: console

   QEMU_EXTRA_FLAGS="-device vhost-vsock-pci,guest-cid=3" \
       west build -p -b qemu_x86_64 samples/net/sockets/vsock_echo -t run

Zephyr prints the CID it got from the device:

.. code-block:: console

   <inf> net_sock_vsock: vsock transport virtio_vsock, local CID 3
   vsock echo server listening on port 1234

Connect from the host, for example with ``socat``:

.. code-block:: console

   $ socat - VSOCK-CONNECT:3:1234
   hello
   hello
