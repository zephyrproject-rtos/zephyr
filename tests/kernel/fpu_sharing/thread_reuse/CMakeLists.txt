# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(fpu_sharing_thread_reuse)

# Reuse the architecture specific FP register load/store helpers of the
# generic FPU sharing test.
target_include_directories(app PRIVATE ../generic/src)

target_sources(app PRIVATE src/main.c)
