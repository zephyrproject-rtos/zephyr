# SPDX-License-Identifier: Apache-2.0

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm64/scripts/linker.ld CACHE INTERNAL "")

# RK3566 reuses the RK3568 pinctrl_soc.h from the sibling leaf SoC directory.
set(rk3566_pinctrl_soc_dir "${CMAKE_CURRENT_SOURCE_DIR}/../rk3568")
zephyr_include_directories("${rk3566_pinctrl_soc_dir}")
