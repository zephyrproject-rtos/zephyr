# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bluetooth_shell)

zephyr_library_include_directories(${ZEPHYR_BASE}/samples/bluetooth)

target_sources(app PRIVATE src/main.c)

if(CONFIG_TEST_BT_SHELL_TMAP_AUDIO OR CONFIG_TEST_BT_SHELL_A2DP_AUDIO)
  set(audio_common "${ZEPHYR_BASE}/samples/bluetooth/audio/common")
  set(tmap_sample "${ZEPHYR_BASE}/samples/bluetooth/audio/tmap_peripheral")
  target_sources(app PRIVATE
    "${tmap_sample}/src/audio_capture.c"
  )
  target_include_directories(app PRIVATE
    "${audio_common}/include"
    "${tmap_sample}/src"
    "${ZEPHYR_BASE}/subsys/bluetooth/audio/shell"
    "${ZEPHYR_BASE}/subsys/bluetooth/host/classic/shell"
  )
  add_subdirectory("${audio_common}" "${CMAKE_CURRENT_BINARY_DIR}/audio_common")
endif()

if(CONFIG_TEST_BT_SHELL_TMAP_AUDIO)
  target_sources(app PRIVATE src/tmap_audio.c)
endif()

if(CONFIG_TEST_BT_SHELL_A2DP_AUDIO)
  target_sources(app PRIVATE src/a2dp_audio.c)
endif()
