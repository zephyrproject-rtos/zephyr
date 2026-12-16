# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bluetooth_audio_playback)

add_subdirectory(${ZEPHYR_BASE}/samples/bluetooth/audio/common audio_common)
target_sources(app PRIVATE src/main.c)
