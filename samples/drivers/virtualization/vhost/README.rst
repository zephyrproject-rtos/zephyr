.. zephyr:code-sample:: vhost
   :name: Vhost sample application

Overview
********

This sample demonstrates the use of the vhost driver subsystem for implementing
VIRTIO backends in Zephyr. The application shows how to:

* Initialize and configure vhost devices
* Handle VIRTIO queue operations
* Process guest requests using the vringh utility
* Implement a basic VIRTIO backend for Xen virtualization

The sample sets up a vhost device that can communicate with VIRTIO frontend
drivers over virtio-mmio on Arm64 or modern virtio-pci on x86-64.

Requirements
************

This sample requires:

* A Xen hypervisor environment
* Xen domain management tools
* A privileged Xen backend domain and a single-vCPU guest using Xen grant references
* An external XenStore server and a XenStore shared ring and event channel
  provided to the domain running the sample

Building and Running
********************

Build the MMIO sample with the following command.

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/virtualization/vhost
   :host-os: unix
   :board: xenvm_arm64
   :goals: build
   :compact:

For PCI, build with ``-b xenvm_x86_64``. The overlay uses PCI function
``0000:00:05.0`` and a fixed 8 KiB BAR0 at ``0xe0000000``. Reserve that
window and slot in the guest, route INTA, and set the XenStore
``backend/virtio/<domid>/<deviceid>/base`` value to ``0xe0000000`` before
guest PCI enumeration. The guest can enable MSI-X with one vector per queue and one for
configuration changes. Otherwise the backend uses INTx. It does not support
BAR relocation or plain guest physical addresses for DMA.

The application will initialize the vhost subsystem and wait for VIRTIO
frontend connections from guest domains. When a guest connects and sends
requests, the sample will process them and provide responses.

Expected Output
***************

When running successfully, you should see output similar to::

   *** Booting Zephyr OS build zephyr-v4.x.x ***
   [00:00:00.000,000] <inf> vhost: VHost device vhost-rng@2000000 ready
   [00:00:00.000,000] <inf> vhost: VHost sample application started, waiting for guest connections...
   [00:00:00.000,000] <dbg> vhost_rng: rng_queue_ready(dev=0x..., queue_id=0)
   [00:00:00.000,000] <dbg> vhost_rng: vringh_kick_handler: queue_id=0

The sample implements a virtio-rng (entropy) backend. The random data is
generated with :c:func:`sys_rand_get`, which is not cryptographically secure;
a production backend must use a hardware entropy source.
