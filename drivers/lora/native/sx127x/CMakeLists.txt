# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_include_directories(../common)

if(CONFIG_LORA_SX127X_NATIVE)
  zephyr_library_sources(sx127x.c)
  zephyr_library_sources_ifdef(CONFIG_LORA_GFSK sx127x_gfsk.c)
endif()

zephyr_library_sources_ifdef(CONFIG_LORA_SX127X_EMUL sx127x_emul.c)

if(CONFIG_LORA_SX127X_EMUL_AIR_NATIVE)
  zephyr_library_sources(sx127x_air_native.c)
  target_sources(native_simulator INTERFACE sx127x_air_native_bottom.c)
endif()
