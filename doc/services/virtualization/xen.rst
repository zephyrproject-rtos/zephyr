.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. _xen_guest:

Running Zephyr on Xen
#####################

This guide assumes familiarity with Xen domains and the ``xl`` toolstack. It starts
Zephyr on Arm64 or x86-64 as an unprivileged guest domain (DomU) from a Linux control
domain (Dom0). It requires a host that runs Xen with the ``xl`` toolstack in Dom0.
To try an Arm64 guest without such a host, see :ref:`xen_qemu_host`.

To run Zephyr itself as the control domain on Arm64, see :ref:`xen_zephyr_dom0`.

For a RISC-V guest that Xen starts without a control domain (dom0less), see
:zephyr:board:`xenvm_riscv64`.

Build the guest image
*********************

Build the :zephyr:code-sample:`synchronization` sample:

.. tabs::

   .. group-tab:: Arm64

      Choose the :zephyr:board:`xenvm_arm64` target that matches the virtual GIC
      exposed to the guest. For GICv2:

      .. zephyr-app-commands::
         :zephyr-app: samples/synchronization
         :board: xenvm_arm64
         :goals: build

      For GICv3:

      .. zephyr-app-commands::
         :zephyr-app: samples/synchronization
         :board: xenvm_arm64//gicv3
         :goals: build

      The guest image is ``build/zephyr/zephyr.bin``.

   .. group-tab:: x86-64

      Build a guest image for :zephyr:board:`xenvm_x86_64`:

      .. zephyr-app-commands::
         :zephyr-app: samples/synchronization
         :board: xenvm_x86_64
         :goals: build

      The guest image is ``build/zephyr/zephyr.elf``. The PVH loader reads the guest
      entry point from a Xen note in the ELF image.

.. _xen_guest_config:

Configure the domain
********************

Create the Xen domain configuration file ``zephyr.conf``:

.. tabs::

   .. group-tab:: Arm64

      .. code-block:: text

         name = "zephyr"
         kernel = "zephyr.bin"
         vcpus = 1
         memory = 16
         gic_version = "v3"

      For ``xenvm_arm64`` with GICv2, change ``gic_version`` to ``"v2"``.

   .. group-tab:: x86-64

      .. code-block:: text

         name = "zephyr"
         type = "pvh"
         kernel = "zephyr.elf"
         vcpus = 1
         memory = 16

The examples allocate one vCPU and 16 MiB of RAM to match the default board
configurations.

Xen describes the guest environment at run time, on Arm64 and RISC-V through a
devicetree. Zephyr instead uses the devicetree and Kconfig settings from build time.
If the two differ, the guest may not boot. Update the Zephyr configuration to match
the domain. For example, changing ``memory`` alone does not change the amount of RAM
Zephyr uses.

.. _xen_start_guest:

Start the guest
***************

Copy the guest image and ``zephyr.conf`` into the same directory in Dom0. From that
directory, create the domain as ``root`` and attach to its paravirtual console:

.. code-block:: shell

   xl create -c zephyr.conf

The sample prints alternating messages from two threads. For example, on Arm64:

.. code-block:: text

   thread_a: Hello World from cpu 0 on xenvm_arm64!
   thread_b: Hello World from cpu 0 on xenvm_arm64!

Press :kbd:`Ctrl+]` to detach without stopping the guest. The guest then appears
alongside ``Domain-0`` in the domain list:

.. code-block:: console

   # xl list
   Name                                        ID   Mem VCPUs  State   Time(s)
   Domain-0                                     0   512     1  r-----     26.9
   zephyr                                       1    16     1  -b----      2.7

To reconnect to the console, run ``xl console zephyr``. To stop the guest, run
``xl destroy zephyr``.

For output before the paravirtual console is ready, enable
:kconfig:option:`CONFIG_XEN_EARLY_CONSOLEIO` in the Zephyr application and rebuild.
This option requires a debug build of Xen.

.. _xen_qemu_host:

Example: Arm64 Xen host in QEMU
*******************************

This example uses the Yocto Project to build a Xen host image with a Linux Dom0, and
runs it in QEMU on a Linux machine. It assumes familiarity with Yocto Project builds.
For background, see the `Yocto Project Quick Build
<https://docs.yoctoproject.org/wrynose/brief-yoctoprojectqs/index.html>`_ and the
`meta-virtualization README
<https://git.yoctoproject.org/meta-virtualization/tree/README.md>`_.

Build the host image
====================

Install the `Yocto Project build host packages
<https://docs.yoctoproject.org/wrynose/ref-manual/system-requirements.html#required-packages-for-the-build-host>`_,
``e2fsprogs``, ``qemu-system-aarch64``, and `kas
<https://kas.readthedocs.io/en/latest/userguide/getting-started.html>`_, which fetches
the layers and configures the build from a single file.

.. warning::

   This test image allows root login without a password. Use it only in an
   isolated emulator. The QEMU command below disables networking.

Save the following configuration as ``~/xen-host/xen-host.yml``:

.. code-block:: yaml

   header:
     version: 14

   machine: qemuarm64
   distro: nodistro
   target: xen-image-minimal

   repos:
     bitbake:
       url: https://git.openembedded.org/bitbake
       branch: "2.18"
       layers:
         .: disabled
     openembedded-core:
       url: https://git.openembedded.org/openembedded-core
       branch: wrynose
       layers:
         meta:
     meta-openembedded:
       url: https://github.com/openembedded/meta-openembedded
       branch: wrynose
       layers:
         meta-oe:
         meta-python:
         meta-networking:
         meta-filesystems:
     meta-virtualization:
       url: https://git.yoctoproject.org/meta-virtualization
       branch: wrynose

   local_conf_header:
     xen-host: |
       INIT_MANAGER = "systemd"
       DISTRO_FEATURES:append = " virtualization xen"
       EXTRA_IMAGE_FEATURES:append = " allow-empty-password empty-root-password allow-root-login"
       SERIAL_CONSOLES:qemuarm64 = "115200;hvc0"
       IMAGE_FSTYPES:qemuarm64 = "ext4"

Build the Xen hypervisor, Linux kernel, and Dom0 root filesystem:

.. code-block:: shell

   cd ~/xen-host
   kas build xen-host.yml

The images are in ``~/xen-host/build/tmp/deploy/images/qemuarm64/``.
The Arm64 boot devicetree describes the Linux kernel loaded by QEMU, so use
the devicetree and kernel from the same build.

Boot the host
=============

Build Zephyr for ``xenvm_arm64//gicv3`` and create ``zephyr.conf`` with
``gic_version = "v3"`` in the Zephyr repository. From there, put both files on a
small ext4 disk, which lets you replace the guest without rebuilding the Dom0 image:

.. code-block:: shell

   mkdir -p ~/xen-host/guest
   cp zephyr.conf build/zephyr/zephyr.bin ~/xen-host/guest/
   mkfs.ext4 -F -d ~/xen-host/guest ~/xen-host/guest.ext4 16M

Start QEMU from the image directory. The boot devicetree expects the Linux kernel at
``0x45000000`` and the root filesystem on ``/dev/vda``. The ``bus`` options make the
guest disk available as ``/dev/vdb``.

.. code-block:: shell

   cd ~/xen-host/build/tmp/deploy/images/qemuarm64
   qemu-system-aarch64 -machine virt,virtualization=on,gic-version=3 \
       -cpu cortex-a57 -m 1024 -nographic -nic none \
       -kernel xen-qemuarm64 \
       -dtb xen-image-minimal-qemuarm64.rootfs.qemuboot.dtb \
       -device loader,file=Image,addr=0x45000000,force-raw=on \
       -drive if=none,id=root,file=xen-image-minimal-qemuarm64.rootfs.ext4,format=raw,snapshot=on \
       -device virtio-blk-device,drive=root,bus=virtio-mmio-bus.0 \
       -drive if=none,id=guest,file=$HOME/xen-host/guest.ext4,format=raw,readonly=on \
       -device virtio-blk-device,drive=guest,bus=virtio-mmio-bus.1

Log in to Linux as ``root`` on the QEMU console. Mount the guest disk and start
Zephyr as described in :ref:`xen_start_guest`:

.. code-block:: shell

   mount -o ro /dev/vdb /mnt
   cd /mnt
   xl create -c zephyr.conf

To exit QEMU, press :kbd:`Ctrl+A` followed by :kbd:`X`. Changes to the Dom0 disk are
discarded.

.. _xen_zephyr_dom0:

Run Zephyr as Dom0
******************

On Arm64, Xen can start Zephyr instead of Linux as the control domain. The
:ref:`xen-dom0 snippet <xen-dom0>` enables :kconfig:option:`CONFIG_XEN_DOM0` and moves the console
to the Xen hypervisor console. See the snippet for the supported boards.

The steps below use ``qemu_cortex_a53``. Run them from the Zephyr repository.

Describe the Dom0 memory
========================

Xen chooses the addresses of the Dom0 RAM and the grant table region at boot and prints
them in its log. For the QEMU command in this section, they are:

.. code-block:: text

   (XEN) Grant table range: 0x00000040200000-0x00000040240000
   (XEN) BANK[0] 0x00000070000000-0x00000078000000 (128MB)
   (XEN) Allocating PPI 16 for event channel interrupt

Describe them in a devicetree overlay named ``xen-dom0.overlay``. Without the
``xen,xen`` node, the build succeeds but leaves Xen support and the console disabled.

.. code-block:: devicetree

   /delete-node/ &sram0;

   / {
           chosen {
                   zephyr,sram = &ram;
           };

           ram: memory@70000000 {
                   compatible = "mmio-sram";
                   reg = <0x0 0x70000000 0x0 DT_SIZE_M(128)>;
           };

           hypervisor: hypervisor@40200000 {
                   compatible = "xen,xen";
                   reg = <0x0 0x40200000 0x0 0x40000>;
                   interrupts = <GIC_PPI 0 IRQ_TYPE_EDGE IRQ_DEFAULT_PRIORITY>;
                   interrupt-parent = <&gic>;
           };
   };

On another board or with a different memory size, boot once, read the addresses from the
Xen log, and rebuild with the updated overlay.

Build Zephyr
============

.. code-block:: shell

   west build -b qemu_cortex_a53 -S xen-dom0 samples/synchronization -- \
       -DEXTRA_DTC_OVERLAY_FILE="$PWD/xen-dom0.overlay"

Boot Xen and Zephyr
===================

Start QEMU with an Arm64 Xen binary, such as the one built in :ref:`xen_qemu_host`:

.. code-block:: shell

   qemu-system-aarch64 -machine virt,gic-version=3,virtualization=on \
       -cpu cortex-a53 -m 1024 -nographic -nic none \
       -kernel ~/xen-host/build/tmp/deploy/images/qemuarm64/xen-qemuarm64 \
       -append "dom0_mem=128M" \
       -device guest-loader,addr=0x50000000,kernel=build/zephyr/zephyr.bin,bootargs=zephyr

The ``guest-loader`` device loads Zephyr and tells Xen where to find the Dom0 image.
Zephyr does not use ``bootargs``, but Xen ignores the ``-append`` options without it.

After the Xen boot log, the sample prints its messages on the same console:

.. code-block:: text

   thread_a: Hello World from cpu 0 on qemu_cortex_a53!
   thread_b: Hello World from cpu 0 on qemu_cortex_a53!

Manage domains
==============

Zephyr has no ``xl`` toolstack. The ``zephyr-xenlib`` module provides an API to create and
control domains, and shell commands such as ``xu list`` and ``xu create``. To enable the
shell commands, add these options to the application:

.. code-block:: cfg

   CONFIG_HEAP_MEM_POOL_SIZE=1048576
   CONFIG_XEN_CONSOLE_SRV=y
   CONFIG_XEN_DOMAIN_MANAGEMENT=y
   CONFIG_XEN_LIBFDT=y
   CONFIG_XEN_SHELL=y
   CONFIG_XEN_STORE_SRV=y
   CONFIG_XEN_SYSCTL_INTERFACE_VERSION=0x16

:kconfig:option:`CONFIG_XEN_SYSCTL_INTERFACE_VERSION` and
:kconfig:option:`CONFIG_XEN_DOMCTL_INTERFACE_VERSION` must match the versions in the public
headers of the running Xen, or commands such as ``xu list`` show no domains. The value
above is for Xen 4.21. Xen 4.20 uses the defaults.

``xu create`` starts a guest from a ``struct xen_domain_cfg`` compiled into the Dom0
application, which also supplies the guest image. It does not read ``zephyr.conf``.

Supported Xen interfaces
************************

Zephyr supports the following Xen interfaces on Arm64 and x86-64:

* :c:group:`xen_event_channels`
* :c:group:`xen_grant_tables`
* Domain watchdog, through the :c:group:`watchdog_interface` API. If the timer
  expires, Xen applies the domain's ``on_watchdog`` policy to the entire guest.
* Console, with two drivers:

  * :kconfig:option:`CONFIG_UART_XEN_HVC` uses the paravirtual console ring that
    ``xl console`` attaches to. The guest boards on this page use it by default.
  * :kconfig:option:`CONFIG_UART_XEN_HVC_CONSOLEIO` writes to the Xen hypervisor
    console. It is for Zephyr as Dom0 (:kconfig:option:`CONFIG_XEN_DOM0`) or as a
    dom0less guest (:kconfig:option:`CONFIG_XEN_DOM0LESS`), which have no console
    daemon to serve the ring.

See :c:group:`xen_support` for all Xen APIs.

The guest boards do not discover devices through XenBus. They do not provide
paravirtual network or block device frontends.
