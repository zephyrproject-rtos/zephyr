# Copyright (c) 2026 Altera Corporation
# SPDX-License-Identifier: Apache-2.0

add_subdirectory(${CONFIG_SOC_SERIES})

# Shared register/handoff headers currently live with the Intel SoCFPGA tree.
zephyr_include_directories(${ZEPHYR_BASE}/soc/intel/intel_socfpga/common)
