# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

# Shared LE Audio playback engines, decoder and output backends.
# Consuming samples add this directory via add_subdirectory().

target_include_directories(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/include)
if(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK OR CONFIG_SAMPLE_BT_AUDIO_MPIPE)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/lc3_decode.c)
endif()
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/audio_playback.c)
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_MPIPE app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/audio_mpipe.c)
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_SINK_I2S app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/pcm_sink_i2s.c)
target_sources_ifdef(CONFIG_SAMPLE_BT_AUDIO_PLAYBACK_SINK_NONE app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/pcm_sink_none.c)
