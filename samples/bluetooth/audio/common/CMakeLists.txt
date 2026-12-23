# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

# Shared LE Audio playback and capture helpers.

target_include_directories(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/include)
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_CAPTURE app PRIVATE
  "${CMAKE_CURRENT_LIST_DIR}/audio_capture.c"
  "${CMAKE_CURRENT_LIST_DIR}/lc3_encode.c"
)
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/audio_playback.c
  ${CMAKE_CURRENT_LIST_DIR}/lc3_decode.c)
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_SINK_I2S app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/pcm_sink_i2s.c)
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_SINK_NONE app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/pcm_sink_none.c)
