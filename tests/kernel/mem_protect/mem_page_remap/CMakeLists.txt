# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mem_page_remap)

# the test calls the kernel-arch interface and the kernel's frame and address-space helpers
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/kernel/include ${ARCH_DIR}/${ARCH}/include)

target_sources(app PRIVATE src/main.c)
