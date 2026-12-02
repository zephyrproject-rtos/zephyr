.. _vhost:

VHost (VIRTIO backend)
######################

Overview
********

VHost is the device-side counterpart of :ref:`VIRTIO <virtio>`: it lets a Zephyr application act
as a VIRTIO device serving a VIRTIO driver that runs in a guest virtual machine.

A **VHost controller** driver handles the hypervisor and transport specific parts and exposes the
API declared in :zephyr_file:`include/zephyr/drivers/vhost.h`. The Xen MMIO controller
(:dtcompatible:`xen,vhost-mmio`) is currently the only one. A **backend** implements the device
logic on top of it, optionally using the vringh helper declared in
:zephyr_file:`include/zephyr/drivers/vhost/vringh.h` to process split virtqueues.

Only split virtqueues are supported; packed virtqueues, indirect descriptors and
``VIRTIO_RING_F_EVENT_IDX`` are not.

The :zephyr:code-sample:`vhost` sample implements a virtio-rng backend for a Xen guest domain.

API Reference
*************

.. doxygengroup:: vhost_apis
.. doxygengroup:: vringh_apis
