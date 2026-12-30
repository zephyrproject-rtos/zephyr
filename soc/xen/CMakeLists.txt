# SPDX-License-Identifier: Apache-2.0

if(CONFIG_ARM64)
  set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm64/scripts/linker.ld CACHE INTERNAL "")
elseif(CONFIG_RISCV)
  set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/riscv/common/linker.ld CACHE INTERNAL "")
elseif(CONFIG_SOC_XENVM_X86_64)
  set(SOC_LINKER_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/linker_x86_64.ld CACHE INTERNAL "")
endif()
