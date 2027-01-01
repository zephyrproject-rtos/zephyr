# Copyright (c) 2023 Intel Corporation
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

# zephyr-keep-sorted-start
zephyr_library_sources_ifdef(CONFIG_ARM_SIP_SVC_HAS_ALTERA_SDM_MAILBOX_FIFO sip_smc_altera_socfpga.c)
# zephyr-keep-sorted-stop
