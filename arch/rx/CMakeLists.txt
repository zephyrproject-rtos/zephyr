# Copyright (c) 2020 KT-Elektronik, Klaucke und Partner GmbH
# Copyright (c) 2024 Renesas Electronics Corporation
# SPDX-License-Identifier: Apache-2.0

add_subdirectory(core)
set_property(GLOBAL PROPERTY PROPERTY_OUTPUT_FORMAT elf32-rx-le) # needed for e.g. objcopy

# Use JSR instead of BSR so that RAM functions can call ROM functions beyond BSR range.
# Keep it out of TOOLCHAIN_C_FLAGS and out of plain options: both are passed to
# --print-libgcc-file-name to select the libgcc directory, and the SDK has no jsr multilib
# for rxv3/dfpu, so the lookup would fall back to a libgcc without __floatundidf. The
# generator expression is stripped for that lookup but still applies to C compilation.
if(CONFIG_ARCH_HAS_RAMFUNC_SUPPORT)
  zephyr_compile_options($<$<COMPILE_LANGUAGE:C>:-mjsr>)
endif()
