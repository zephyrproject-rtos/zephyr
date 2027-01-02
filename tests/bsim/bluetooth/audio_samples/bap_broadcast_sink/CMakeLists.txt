# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bap_broadcast_sink_self_tests)

add_subdirectory(${ZEPHYR_BASE}/samples/bluetooth/audio/common audio_common)

set(bap_broadcast_sink_path ${ZEPHYR_BASE}/samples/bluetooth/audio/bap_broadcast_sink)

target_sources(app PRIVATE
  ${bap_broadcast_sink_path}/src/main.c
  ${bap_broadcast_sink_path}/src/stream_rx.c
)

if(NOT CONFIG_SAMPLE_BT_AUDIO_PLAYBACK)
  zephyr_sources_ifdef(CONFIG_LIBLC3 ${bap_broadcast_sink_path}/src/lc3.c)
endif()

if(CONFIG_USE_USB_AUDIO_OUTPUT)
  include(${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake)
  target_sources(app PRIVATE ${bap_broadcast_sink_path}/src/usb.c)
endif()


target_sources(app PRIVATE
  src/broadcast_sink_test.c
  src/test_main.c
)

zephyr_library_include_directories(${ZEPHYR_BASE}/samples/bluetooth)

zephyr_include_directories(
  ${BSIM_COMPONENTS_PATH}/libUtilv1/src/
  ${BSIM_COMPONENTS_PATH}/libPhyComv1/src/
  )
