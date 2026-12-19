# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bap_broadcast_sink)

add_subdirectory(${ZEPHYR_BASE}/samples/bluetooth/audio/common audio_common)

target_sources(app PRIVATE
  src/main.c
  src/stream_rx.c
)

if(CONFIG_ENABLE_LC3 AND NOT CONFIG_SAMPLE_BT_AUDIO_PLAYBACK AND NOT CONFIG_SAMPLE_BT_AUDIO_MPIPE)
  target_sources_ifdef(CONFIG_ENABLE_LC3 app PRIVATE src/lc3.c)
endif()

if(CONFIG_USE_CODEC_AUDIO_OUTPUT)
  target_sources(app PRIVATE src/hw_codec.c)
endif()

if(CONFIG_USE_USB_AUDIO_OUTPUT)
  include(${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake)
  target_sources(app PRIVATE src/usb.c)
endif()
