# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sx126x_air)

# The application is the one of the SX127x test, with the other radio
target_sources(app PRIVATE ../sx127x_air/src/main.c)
