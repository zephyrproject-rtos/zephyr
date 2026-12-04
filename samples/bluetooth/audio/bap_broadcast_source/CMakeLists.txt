# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bap_broadcast_source)

target_sources(app PRIVATE
  src/main.c
)

target_sources_ifdef(CONFIG_AUDIO_INPUT_STREAM app PRIVATE src/audio_in.c)
target_sources_ifdef(CONFIG_CHAN_MAP_UPDATE app PRIVATE src/chan_map.c)
target_sources_ifdef(CONFIG_CHAN_METRICS_PRINT app PRIVATE src/chan_metrics.c)
target_sources_ifdef(CONFIG_VS_FATAL_PRINT app PRIVATE src/vs_fatal.c)

if(CONFIG_AUDIO_INPUT_TIMED AND CONFIG_USE_USB_AUDIO_INPUT)
  target_sources(app PRIVATE src/usb_sof_nrf.c)
endif()

if(CONFIG_USE_USB_AUDIO_INPUT)
  include(${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake)
endif()

if(CONFIG_BT_LL_SW_SPLIT AND CONFIG_CODE_DATA_RELOCATION_SRAM)
  zephyr_code_relocate(LIBRARY subsys__bluetooth__controller__ll_sw__nordic LOCATION RAM NOKEEP)

  # Controller code outside the Nordic LLL used by the radio, radio timer and LLL handlers,
  # channel selection and mayfly, and by the ticker
  set(ctlr_dir ${ZEPHYR_BASE}/subsys/bluetooth/controller)
  zephyr_code_relocate(FILES
    ${ctlr_dir}/ll_sw/shared/lll/lll_chan.c
    ${ctlr_dir}/util/util.c
    ${ctlr_dir}/util/mayfly.c
    ${ctlr_dir}/util/memq.c
    ${ctlr_dir}/ticker/ticker.c
    LOCATION RAM NOKEEP)
endif()
