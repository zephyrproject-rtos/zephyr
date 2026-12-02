# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

# Shared LE Audio playback helper for the samples under
# samples/bluetooth/audio/. Consuming samples add this directory via
# add_subdirectory() and include <audio_playback.h>.

target_include_directories(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/include)
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/audio_playback.c
  ${CMAKE_CURRENT_LIST_DIR}/lc3_decode.c)
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_SINK_I2S app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/pcm_sink_i2s.c)
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_SINK_NONE app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/pcm_sink_none.c)

target_sources_ifdef(CONFIG_SAMPLE_TMAP_AUDIO_CAPTURE app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/audio_capture.c)

if(CONFIG_BT_SHELL AND CONFIG_SAMPLE_TMAP_AUDIO_CAPTURE)
  target_include_directories(app PRIVATE "${ZEPHYR_BASE}/subsys/bluetooth/audio/shell")
  target_sources_ifdef(CONFIG_BT_TMAP app PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/shell/tmap_shell_audio.c)
  if(CONFIG_BT_A2DP)
    target_include_directories(app PRIVATE
      "${ZEPHYR_BASE}/subsys/bluetooth/host/classic/shell")
    target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/shell/a2dp_shell_audio.c)
  endif()
endif()
