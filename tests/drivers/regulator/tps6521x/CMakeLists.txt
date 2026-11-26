# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(regulator_tps6521x)

if(NOT CONFIG_TEST_TPS6521X_PARENT_DISABLED)
  target_sources(app PRIVATE src/emul_tps6521x.c)
endif()

if(CONFIG_TEST_TPS6521X_ID_MISMATCH)
  target_sources(app PRIVATE src/id_mismatch.c)
elseif(CONFIG_TEST_TPS6521X_RAIL_DISABLED)
  target_sources(app PRIVATE src/rail_disabled.c)
elseif(CONFIG_TEST_TPS6521X_PARENT_DISABLED)
  target_sources(app PRIVATE src/parent_disabled.c)
elseif(CONFIG_TEST_TPS6521X_LDO1_BOOT_LDO)
  target_sources(app PRIVATE src/ldo1_boot_ldo.c)
else()
  target_sources(app PRIVATE src/main.c)
endif()
