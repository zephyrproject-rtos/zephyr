.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

**Multimedia Pipeline (mpipe)**
  The new experimental :ref:`Multimedia Pipeline (mpipe) <mpipe>` subsystem builds media
  applications from source, transform and sink elements linked into a pipeline, with a topology
  dump and a shell-driven player.

**Scheduler and kernel object tracking**
  CPU affinity masks (:kconfig:option:`CONFIG_SCHED_CPU_MASK`) are now supported on all
  :ref:`scheduler backends <smp_cpu_mask>`, and the :ref:`object core framework
  <object_cores_api>` no longer keeps registry state inside the objects it tracks.

**Connectivity**
  This release extends the wireless and IP stacks:

  - A native LoRaWAN 1.0.x Class A backend
    (:kconfig:option:`CONFIG_LORA_MODULE_BACKEND_NATIVE`) that needs no external stack.

  - 802.11k/v/r and MBO roaming support in the ESP32 Wi-Fi driver.

  - A DHCPv4 client that cleans up the address, DNS servers and gateway of a lease it gives up.

**Security hardening**
  The :ref:`hardening tool <hardening>` now works from a validated database of recommendations
  with rationales and profiles, Secure Storage reports authentication failures with dedicated
  PSA error codes, and Mbed TLS is updated to 4.1.1.
