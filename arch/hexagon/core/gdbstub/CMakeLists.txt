# SPDX-License-Identifier: Apache-2.0
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.

zephyr_library_sources(gdbstub.c packet.c)
zephyr_library_sources_ifdef(CONFIG_HEXAGON_MMU mmu.c)
zephyr_library_sources_ifdef(CONFIG_HEXAGON_GDBSTUB_WATCH watch.c)
zephyr_library_sources_ifdef(CONFIG_GDBSTUB_LLDB lldb.c)
