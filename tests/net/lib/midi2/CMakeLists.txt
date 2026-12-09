# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(netmidi2)

# Start stack variables at zero so an uncomputed digest is deterministic.
zephyr_compile_options(-ftrivial-auto-var-init=zero)

target_sources(app PRIVATE src/main.c)
