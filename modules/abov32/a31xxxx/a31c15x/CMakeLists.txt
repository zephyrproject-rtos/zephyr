# Copyright (c) 2026 ABOV Semiconductor Co.,Ltd.
#
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(
${ZEPHYR_CURRENT_MODULE_DIR}/audk32/ProductConfig/A31xxxx/Config
${ZEPHYR_CURRENT_MODULE_DIR}/audk32/ProductConfig/A31xxxx/A31C15x/Config
)

zephyr_compile_definitions(
_RTE_
AUDK32_FEATURE_HLL_SUPPORT
EXTRN_SUBFAMILY_A31C15x
)

zephyr_compile_definitions_ifdef(CONFIG_SOC_A31C156 EXTRN_VARIANT_A31C156RLN)
