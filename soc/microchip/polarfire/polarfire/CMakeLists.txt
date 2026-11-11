# SPDX-License-Identifier: Apache-2.0

zephyr_sources_ifdef(CONFIG_SOC_MPFS_HAL_EARLY_INIT soc.c)
zephyr_sources_ifdef(CONFIG_SOC_RESET_HOOK entry.S)

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/riscv/common/linker.ld CACHE INTERNAL "")
