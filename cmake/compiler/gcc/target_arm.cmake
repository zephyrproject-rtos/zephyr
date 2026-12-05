# SPDX-License-Identifier: Apache-2.0

set(ARM_C_FLAGS)

if(DEFINED GCC_M_ARCH)
  # The CPU alone cannot express the requested architecture features
  list(APPEND ARM_C_FLAGS   -march=${GCC_M_ARCH})
  if(DEFINED GCC_M_TUNE)
    list(APPEND ARM_C_FLAGS -mtune=${GCC_M_TUNE})
  endif()
else()
  list(APPEND ARM_C_FLAGS   -mcpu=${GCC_M_CPU})
endif()

if(CONFIG_COMPILER_ISA_THUMB2)
  list(APPEND ARM_C_FLAGS   -mthumb)
endif()

list(APPEND ARM_C_FLAGS -mabi=aapcs)

if(CONFIG_BIG_ENDIAN)
  list(APPEND TOOLCHAIN_C_FLAGS -mbig-endian)
  list(APPEND TOOLCHAIN_LD_FLAGS -mbig-endian)
endif()

if(CONFIG_FPU)
  if("${GCC_M_FPU}" STREQUAL "auto" AND NOT CONFIG_CPU_HAS_FPU_DOUBLE_PRECISION)
    # GCC derives MVE capability from -mcpu, so -mfpu=fpv5-sp-d16 does not
    # disable mve.fp (unlike clang).  When the SoC has only a single-precision
    # FPU but GCC_M_FPU resolved to "auto", gcc would otherwise assume the
    # full double-precision FPU implied by the CPU default.  Override it
    # explicitly so that double-precision FP instructions are not emitted.
    list(APPEND ARM_C_FLAGS   -mfpu=fpv5-sp-d16)
  else()
    list(APPEND ARM_C_FLAGS   -mfpu=${GCC_M_FPU})
  endif()

  if(CONFIG_DCLS AND NOT CONFIG_FP_HARDABI)
    # If the processor is equipped with VFP and configured in DCLS topology,
    # the FP "hard" ABI must be used in order to facilitate the FP register
    # initialisation and synchronisation.
    set(FORCE_FP_HARDABI TRUE)
  endif()

  if(CONFIG_FP_HARDABI OR FORCE_FP_HARDABI)
    list(APPEND ARM_C_FLAGS   -mfloat-abi=hard)
  elseif(CONFIG_FP_SOFTABI)
    list(APPEND ARM_C_FLAGS   -mfloat-abi=softfp)
  endif()
endif()

if(CONFIG_FP16)
  if(CONFIG_FP16_IEEE)
    list(APPEND ARM_C_FLAGS   -mfp16-format=ieee)
  elseif(CONFIG_FP16_ALT)
    list(APPEND ARM_C_FLAGS   -mfp16-format=alternative)
  endif()
endif()

list(APPEND TOOLCHAIN_C_FLAGS ${ARM_C_FLAGS})
list(APPEND TOOLCHAIN_GROUPED_LD_FLAGS ARM_C_FLAGS)

# Flags not supported by llext linker
# (regexps are supported and match whole word)
set(LLEXT_REMOVE_FLAGS
  -fno-pic
  -fno-pie
  -ffunction-sections
  -fdata-sections
  -Os
)

# Flags to be added to llext code compilation. -mthumb must not be forced
# on ARMv6-A (ARM1176), where the kernel runs in ARM mode and Thumb
# extensions break the interworking the linker emits. -mlong-calls stays
# on all targets so extensions can call kernel functions outside their
# code section's PC-relative branch range.
if(CONFIG_CPU_AARCH32_ARMV6)
  set(LLEXT_APPEND_FLAGS
    -mlong-calls
  )
else()
  set(LLEXT_APPEND_FLAGS
    -mlong-calls
    -mthumb
  )
endif()

list(APPEND LLEXT_EDK_REMOVE_FLAGS
    --sysroot=.*
    -fmacro-prefix-map=.*
    -g.*
)

list(APPEND LLEXT_EDK_APPEND_FLAGS
    -nodefaultlibs
)
