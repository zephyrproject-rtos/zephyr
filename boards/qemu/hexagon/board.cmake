# SPDX-License-Identifier: Apache-2.0
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.

set(SUPPORTED_EMU_PLATFORMS qemu)
set(QEMU_BINARY_SUFFIX hexagon)

# Upstream QEMU has no Hexagon system emulation. The Hexagon LLVM
# cross-toolchain bundles qemu-system-hexagon next to the compiler in its
# bin/ directory, so look there before PATH. TOOLCHAIN_HOME is that
# directory for both the hexagon and the host/llvm toolchain variants.
if(TOOLCHAIN_HOME)
  list(APPEND QEMU_BINARY_HINTS ${TOOLCHAIN_HOME})
endif()

# The default CPU of the virt machine differs between QEMU versions. Pin it to
# the version of the loadlinux passed below.
set(QEMU_CPU_TYPE v73)

# virtio-mmio-bus.N is the transport of virtio_mmioN in the devicetree.
# Devices use: 0 block, 1 filesystem, 2 network, 3 entropy, 4 console.
if(CONFIG_ENTROPY_VIRTIO)
  set(QEMU_VIRTIO_ENTROPY_FLAGS -device virtio-rng-device,bus=virtio-mmio-bus.3)
endif()

# The block device itself is added by cmake/emu/qemu/virtio_blk.cmake.
set(QEMU_VIRTIO_BLK_TRANSPORT bus=virtio-mmio-bus.0)

set(QEMU_BOARD_FLAGS
  -machine virt
  -cpu ${QEMU_CPU_TYPE}
  -m 4G
  ${QEMU_VIRTIO_ENTROPY_FLAGS}
)

set(QEMU_SMP_FLAGS -smp cpus=${CONFIG_MP_MAX_NUM_CPUS})

# Hexagon boots Zephyr as an H2 hypervisor guest.  QEMU loads H2's
# "loadlinux" as -bios; H2 then boots the Zephyr ELF placed at the
# guest load address via -device loader.
#
# The Hexagon LLVM cross-toolchain (clang+llvm-*-cross-hexagon-*) ships its
# own hexagon_loadlinux_v* firmware under <toolchain>/share/qemu/. Pass the one
# for the emulated CPU with -bios, because not every QEMU version loads it by
# default. An empty HEXAGON_H2_LOADLINUX leaves the choice to QEMU.
if(TOOLCHAIN_HOME)
  get_filename_component(toolchain_loadlinux
    "${TOOLCHAIN_HOME}/../share/qemu/hexagon_loadlinux_${QEMU_CPU_TYPE}" ABSOLUTE)
  if(NOT EXISTS "${toolchain_loadlinux}")
    set(toolchain_loadlinux "")
  endif()
endif()

if(DEFINED ENV{HEXAGON_H2_LOADLINUX})
  set(HEXAGON_H2_LOADLINUX "$ENV{HEXAGON_H2_LOADLINUX}")
endif()

if(NOT DEFINED HEXAGON_H2_LOADLINUX)
  set(HEXAGON_H2_LOADLINUX "${toolchain_loadlinux}")
elseif(HEXAGON_H2_LOADLINUX)
  get_filename_component(HEXAGON_H2_LOADLINUX "${HEXAGON_H2_LOADLINUX}" ABSOLUTE)

  if(NOT EXISTS "${HEXAGON_H2_LOADLINUX}")
    message(WARNING
      "HEXAGON_H2_LOADLINUX set but not found at: ${HEXAGON_H2_LOADLINUX}\n"
      "Falling back to the loadlinux shipped with the toolchain."
    )
    set(HEXAGON_H2_LOADLINUX "${toolchain_loadlinux}")
  endif()
endif()

if(HEXAGON_H2_LOADLINUX)
  set(QEMU_KERNEL_OPTION "-bios;${HEXAGON_H2_LOADLINUX}")
else()
  set(QEMU_KERNEL_OPTION "")
endif()

list(APPEND QEMU_EXTRA_FLAGS
  "-device;loader,file=${ZEPHYR_BINARY_DIR}/${KERNEL_ELF_NAME}"
)

board_set_debugger_ifnset(qemu)
