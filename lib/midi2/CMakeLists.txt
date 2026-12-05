# Copyright (c) 2025 Titouan Christophe
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_MIDI2_UMP_STREAM_RESPONDER)
  zephyr_include_directories(.)
  zephyr_sources(ump_stream_responder.c)
endif()

zephyr_sources_ifdef(CONFIG_MIDI2_MIDI1_UMP midi1_ump.c)
