# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

# Emulated CAN bus, optionally bridged to a host SocketCAN interface.

if(CONFIG_CAN_KVASER_PCI OR CONFIG_CAN_CTUCANFD_PCI)
  # Add CAN bus 0 only when QEMU-emulated CAN hardware is actually needed
  qemu_append_flags(-object can-bus,id=canbus0-bus)

  if(NOT "${CONFIG_CAN_QEMU_IFACE_NAME}" STREQUAL "")
    # Connect CAN bus 0 to host SocketCAN interface
    qemu_append_flags(
      -object can-host-socketcan,id=canhost0,if=${CONFIG_CAN_QEMU_IFACE_NAME},canbus=canbus0-bus
    )
  endif()
endif()

if(CONFIG_CAN_KVASER_PCI)
  # Emulate a single-channel Kvaser PCIcan card connected to CAN bus 0
  qemu_append_flags(-device kvaser_pci,canbus=canbus0-bus)
endif()

if(CONFIG_CAN_CTUCANFD_PCI)
  # Emulate a dual-channel CUT CAN FD card connected to CAN bus 0
  qemu_append_flags(-device ctucan_pci,canbus0=canbus0-bus,canbus1=canbus0-bus)
endif()
