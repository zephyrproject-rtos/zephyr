# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)
zephyr_sources(
  qcr373_rf.c
  qcr373_wifi.c
)
zephyr_linker_sources(SECTIONS qcr373_wram.ld)
