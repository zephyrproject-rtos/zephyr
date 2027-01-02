# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(kernel_common)

target_sources(app PRIVATE
  src/atomic.c
  src/bitarray.c
  src/byteorder.c
  src/clock.c
  src/main.c
  src/nonblocking.c
  src/timeout_order.c
  src/multilib.c
  src/errno.c
  src/boot_delay.c
  src/pow2.c
  src/sys_init.c
)

target_sources_ifdef(
  CONFIG_STATIC_INIT_GNU
  app PRIVATE
  src/constructor.c
)

target_sources_ifdef(
  CONFIG_IRQ_OFFLOAD
  app PRIVATE
  src/irq_offload.c
)

# Only these architectures implement the I/O port functions
if(CONFIG_ISA_ARCV2 OR (CONFIG_X86 AND NOT CONFIG_X86_64))
  target_sources(app PRIVATE src/sys_io.c)
endif()
