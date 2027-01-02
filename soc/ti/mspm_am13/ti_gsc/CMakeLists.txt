# Copyright (c) 2026 Texas Instruments Incorporated
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(soc_gsc.c)
zephyr_library_sources_ifdef(CONFIG_SOC_GSC_POLICY soc_gsc_policy.c)
