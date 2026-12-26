# Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

set(SOC_LINKER_SCRIPT
  "${ZEPHYR_BASE}/include/zephyr/arch/arm64/scripts/linker.ld"
  CACHE INTERNAL ""
)

zephyr_sources_ifdef(CONFIG_CPU_FREQ_PSTATE_SET_SOC cpu_freq.c)
