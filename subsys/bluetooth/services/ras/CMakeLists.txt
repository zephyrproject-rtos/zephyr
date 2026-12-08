# Copyright (c) 2026 NXP
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_sources(ras_codec.c)
zephyr_library_sources_ifdef(CONFIG_BT_RAS_RRSP rrsp.c)
zephyr_library_sources_ifdef(CONFIG_BT_RAS_RREQ rreq.c ras_step_pair.c)
