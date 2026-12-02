.. zephyr:code-sample:: pcie-epf-test
   :name: PCI endpoint test function

   Expose a PCI endpoint test function to a Linux host through the QEMU EPC
   device.

Overview
********

This sample adds the PCI endpoint test function to the QEMU PCI endpoint
controller (EPC) device and starts the link. The endpoint function implements the
register interface expected by the Linux ``pci_endpoint_test`` host driver,
so Linux userspace can exercise read, write, copy and interrupt tests against
the Zephyr endpoint.

Prerequisites
*************

Use the `linux-epf-autotest`_ checkout for patched QEMU v11.1.3 and the
Linux v6.13.12 host guest. The patched QEMU exposes ``qemu-epc`` as PCI
device ``1b36:0015``. From the root of that checkout, build QEMU and the
Linux guest's root filesystem.

.. code-block:: console

   $ git submodule sync
   $ git submodule update --init
   $ make qemu-system-x86_64
   $ make defconfig
   $ make build
   $ make rootfs.img

On a fresh checkout, create the Linux kernel configuration and the
:file:`results/linux` log directory before building. With those in place,
run ``make linux && make pcitest``. The ``linux`` target applies the INTx
patch, and ``pcitest`` puts the utility in :file:`tests/rc/pcitest`.

.. code-block:: console

   $ git -C linux checkout v6.13.12
   $ make -C linux x86_64_defconfig
   $ linux/scripts/config --file linux/.config -e PCI_ENDPOINT_TEST -e BLK_DEV_NVME
   $ mkdir -p results/linux
   $ make linux && make pcitest

Building
********

From the Zephyr repository root, set the path to the patched QEMU build
directory and add the EPC device before configuring the sample.

.. code-block:: console

   $ export QEMU_BIN_PATH=/path/to/linux-epf-autotest/qemu/build
   $ export QEMU_EXTRA_FLAGS="-device qemu-epc"

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/pcie/endpoint/epf_test
   :board: qemu_x86_64
   :goals: build

Running
*******

Start the Zephyr endpoint and wait for ``PCI endpoint test function started``
on its console. Keep this QEMU instance running.

.. code-block:: console

   $ west build -t run

In a second terminal, change to the root of the ``linux-epf-autotest``
checkout and start the Linux root complex. The ``0`` argument selects the
host with ``epf-bridge``, which connects to the Zephyr endpoint over
:file:`/tmp/qemu-epc.sock`. The second argument is the QEMU debug log path.

.. code-block:: console

   $ cd /path/to/linux-epf-autotest
   $ ./launch_qemu.sh 0 results/linux/qemu.rc.log

The Linux guest runs :file:`tests/rc/test.sh` on boot and powers off when it
finishes. Check the Linux console for the individual ``pcitest`` results for
``READ``, ``WRITE``, and ``COPY``.

Doorbell
********

The test function implements the doorbell commands of the Linux
``pci-epf-test`` function: it allocates a doorbell with
``pcie_epf_alloc_doorbell()`` and reports where the host rings it. The QEMU EPC
device provides the doorbell when its devicetree node has an interrupt and a
doorbell range, which :file:`doorbell.overlay` adds:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/pcie/endpoint/epf_test
   :board: qemu_x86_64
   :gen-args: -DEXTRA_DTC_OVERLAY_FILE=doorbell.overlay
   :goals: build run

The host then passes the ``pcie_ep_doorbell`` test of the ``pci_endpoint_test``
selftest. It needs a QEMU EPC device model with the doorbell registers.

.. _linux-epf-autotest: https://github.com/soburi/linux-epf-autotest
