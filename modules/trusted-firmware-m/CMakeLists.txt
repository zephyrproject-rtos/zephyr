# Copyright (c) 2019 - 2023 Linaro
# Copyright (c) 2020 - 2023 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_BUILD_WITH_TFM)

  macro(kconfig_bool_to_tfm kconfig_option tfm_option)
    if(${kconfig_option})
      set(value ON)
    else()
      set(value OFF)
    endif()
    list(APPEND TFM_CMAKE_ARGS -D${tfm_option}=${value})
  endmacro()

  kconfig_bool_to_tfm(CONFIG_TFM_PARTITION_PROTECTED_STORAGE
                             TFM_PARTITION_PROTECTED_STORAGE)
  kconfig_bool_to_tfm(CONFIG_TFM_PARTITION_INTERNAL_TRUSTED_STORAGE
                             TFM_PARTITION_INTERNAL_TRUSTED_STORAGE)
  kconfig_bool_to_tfm(CONFIG_TFM_PARTITION_CRYPTO
                             TFM_PARTITION_CRYPTO)
  kconfig_bool_to_tfm(CONFIG_TFM_PARTITION_PLATFORM
                             TFM_PARTITION_PLATFORM)
  kconfig_bool_to_tfm(CONFIG_TFM_PARTITION_INITIAL_ATTESTATION
                             TFM_PARTITION_INITIAL_ATTESTATION)
  kconfig_bool_to_tfm(CONFIG_TFM_PARTITION_FIRMWARE_UPDATE
                             TFM_PARTITION_FIRMWARE_UPDATE)

  # PSA API awareness for the Non-Secure application
  target_compile_definitions(app PRIVATE "TFM_PSA_API")

  if(CONFIG_TFM_BL1)
    list(APPEND TFM_CMAKE_ARGS -DBL1:BOOL=ON)
    if(CONFIG_TFM_BL2_SIGNING_KEY_PATH)
      list(APPEND TFM_CMAKE_ARGS -DTFM_BL2_SIGNING_KEY_PATH=${CONFIG_TFM_BL2_SIGNING_KEY_PATH})
    endif()
  endif()

  # Treat any warning as error
  if(CONFIG_COMPILER_WARNINGS_AS_ERRORS)
    list(APPEND TFM_CMAKE_ARGS -DCONFIG_TFM_WARNINGS_ARE_ERRORS:BOOL=ON)
  endif()

  if(CONFIG_TFM_SFN)
    list(APPEND TFM_CMAKE_ARGS -DCONFIG_TFM_SPM_BACKEND="SFN")
  else() # CONFIG_TFM_IPC
    list(APPEND TFM_CMAKE_ARGS -DCONFIG_TFM_SPM_BACKEND="IPC")
  endif()
  if(CONFIG_TFM_BL2)
    list(APPEND TFM_CMAKE_ARGS -DBL2=TRUE)
    list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_IMAGE_VERSION_S=${CONFIG_TFM_IMAGE_VERSION_S})
    list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_IMAGE_VERSION_NS=${CONFIG_TFM_IMAGE_VERSION_NS})
    list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_SIGNATURE_TYPE=${CONFIG_TFM_MCUBOOT_SIGNATURE_TYPE})

    if(CONFIG_TFM_MCUBOOT_ENCRYPTION)
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_ENC_IMAGES:BOOL=ON)
      if(CONFIG_TFM_MCUBOOT_ENCRYPTION_RSA_OAEP)
        # imgtool rejects an encryption key whose type differs from the
        # signing key's, so RSA-OAEP requires signing with RSA too.
        if(NOT CONFIG_TFM_MCUBOOT_SIGNATURE_TYPE MATCHES "^RSA-")
          message(FATAL_ERROR
            "TFM_MCUBOOT_ENCRYPTION_RSA_OAEP requires an RSA signature type, "
            "but TFM_MCUBOOT_SIGNATURE_TYPE is ${CONFIG_TFM_MCUBOOT_SIGNATURE_TYPE}")
        endif()
        list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_ENCRYPT_RSA:BOOL=ON)
        list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_ENCRYPT_KW:BOOL=OFF)
      elseif(CONFIG_TFM_MCUBOOT_ENCRYPTION_AES_KW)
        list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_ENCRYPT_RSA:BOOL=OFF)
        list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_ENCRYPT_KW:BOOL=ON)
      endif()
      if(NOT CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_LEN MATCHES "^(128|256)$")
        message(FATAL_ERROR
          "TFM_MCUBOOT_ENCRYPTION_KEY_LEN must be 128 or 256, "
          "but is ${CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_LEN}")
      endif()
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_ENC_KEY_LEN=${CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_LEN})
      string(CONFIGURE ${CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_FILE} CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_FILE)

      # Emit a warning if using one of the default MCUboot key files
      set(tfm_mcuboot_default_encryption_files
        ${ZEPHYR_MCUBOOT_MODULE_DIR}/enc-rsa2048-priv.pem
        ${ZEPHYR_MCUBOOT_MODULE_DIR}/enc-aes128kw.b64
        ${ZEPHYR_MCUBOOT_MODULE_DIR}/enc-aes256kw.b64
      )
      if(CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_FILE IN_LIST tfm_mcuboot_default_encryption_files)
        message(WARNING
          "WARNING: TFM_MCUBOOT_ENCRYPTION_KEY_FILE is the publicly known MCUboot test key "
          "${CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_FILE}: the encrypted images are NOT "
          "confidential. Use your own key for production.")
      endif()

      # BL2 embeds the private key and holds a single key for both images
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_KEY_ENC=${CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_FILE})
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_KEY_ENC_NS=${CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_FILE})
    else()
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_ENC_IMAGES:BOOL=OFF)
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_ENCRYPT_RSA:BOOL=OFF)
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_ENCRYPT_KW:BOOL=OFF)
    endif()

    # Configure which format to include the public key in the image manifest.
    #
    # Note: we disable MCUBOOT_BUILTIN_KEY because starting from TF-M v2.3
    # this would mean that the key is being passed through key ID. Currently
    # we don't support this in Zephyr because this requires an extra patch
    # (provided by TF-M) to be applied in MCUboot, but this has not been
    # accepted on upstream MCUboot (which is the one used in Zephyr).
    if(${CONFIG_TFM_PUBLIC_KEY_FORMAT_FULL})
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_BUILTIN_KEY=OFF)
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_HW_KEY=ON)
      set(TFM_PUBLIC_KEY_FORMAT full)
    else()  # CONFIG_TFM_PUBLIC_KEY_FORMAT_HASH
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_BUILTIN_KEY=OFF)
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_HW_KEY=OFF)
      set(TFM_PUBLIC_KEY_FORMAT hash)
    endif()

    foreach(SUFFIX IN ITEMS "S" "NS")
      string(CONFIGURE ${CONFIG_TFM_KEY_FILE_${SUFFIX}} CONFIG_TFM_KEY_FILE_${SUFFIX})
      list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_KEY_${SUFFIX}=${CONFIG_TFM_KEY_FILE_${SUFFIX}})
    endforeach()

    # Supply path to MCUboot for TF-M build
    list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_PATH=${ZEPHYR_MCUBOOT_MODULE_DIR})
  else()
    list(APPEND TFM_CMAKE_ARGS -DBL2=FALSE)
  endif()
  if(CONFIG_TFM_ISOLATION_LEVEL)
    list(APPEND TFM_CMAKE_ARGS -DTFM_ISOLATION_LEVEL=${CONFIG_TFM_ISOLATION_LEVEL})
  endif()
  if(CONFIG_TFM_ITS_NUM_ASSETS_OVERRIDE)
    list(APPEND TFM_CMAKE_ARGS -DITS_NUM_ASSETS=${CONFIG_TFM_ITS_NUM_ASSETS})
  endif()
  if(CONFIG_TFM_ITS_MAX_ASSET_SIZE_OVERRIDE)
    list(APPEND TFM_CMAKE_ARGS -DITS_MAX_ASSET_SIZE=${CONFIG_TFM_ITS_MAX_ASSET_SIZE})
  endif()
  if(CONFIG_TFM_PROFILE)
    list(APPEND TFM_CMAKE_ARGS -DTFM_PROFILE=${CONFIG_TFM_PROFILE})
  endif()
  if(CONFIG_TFM_CMAKE_BUILD_TYPE_RELEASE)
    set(TFM_CMAKE_BUILD_TYPE "Release")
  elseif(CONFIG_TFM_CMAKE_BUILD_TYPE_MINSIZEREL)
    set(TFM_CMAKE_BUILD_TYPE "MinSizeRel")
  elseif(CONFIG_TFM_CMAKE_BUILD_TYPE_DEBUG)
    set(TFM_CMAKE_BUILD_TYPE "Debug")
  else()
    set(TFM_CMAKE_BUILD_TYPE "RelWithDebInfo")
  endif()
  if(DEFINED CONFIG_TFM_MCUBOOT_IMAGE_NUMBER)
    list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_IMAGE_NUMBER=${CONFIG_TFM_MCUBOOT_IMAGE_NUMBER})
  endif()

  kconfig_bool_to_tfm(CONFIG_TFM_DUMMY_PROVISIONING TFM_DUMMY_PROVISIONING)

  kconfig_bool_to_tfm(CONFIG_TFM_EXCEPTION_INFO_DUMP TFM_EXCEPTION_INFO_DUMP)

  kconfig_bool_to_tfm(CONFIG_TFM_PS_ROLLBACK_PROTECTION PS_ROLLBACK_PROTECTION)

  if(CONFIG_TFM_BL2)
    if(CONFIG_TFM_BL2_LOG_LEVEL_DEBUG)
      set(TFM_BL2_LOG_LEVEL "LOG_LEVEL_VERBOSE")
    elseif(CONFIG_TFM_BL2_LOG_LEVEL_INFO)
      set(TFM_BL2_LOG_LEVEL "LOG_LEVEL_INFO")
    elseif(CONFIG_TFM_BL2_LOG_LEVEL_WARNING)
      set(TFM_BL2_LOG_LEVEL "LOG_LEVEL_WARNING")
    elseif(CONFIG_TFM_BL2_LOG_LEVEL_ERROR)
      set(TFM_BL2_LOG_LEVEL "LOG_LEVEL_ERROR")
    elseif(CONFIG_TFM_BL2_LOG_LEVEL_OFF OR CONFIG_TFM_LOG_LEVEL_SILENCE)
      set(TFM_BL2_LOG_LEVEL "LOG_LEVEL_NONE")
    endif()

    if(DEFINED TFM_BL2_LOG_LEVEL)
      # BL2 uses MCUBOOT_LOG_LEVEL configuration
      list(APPEND TFM_CMAKE_ARGS -DTFM_BL2_LOG_LEVEL=${TFM_BL2_LOG_LEVEL})
    endif()
  endif()

  if(CONFIG_TFM_PARTITION_LOG_LEVEL_DEBUG)
    set(TFM_PARTITION_LOG_LEVEL "LOG_LEVEL_VERBOSE")
  elseif(CONFIG_TFM_PARTITION_LOG_LEVEL_INFO)
    set(TFM_PARTITION_LOG_LEVEL "LOG_LEVEL_INFO")
  elseif(CONFIG_TFM_PARTITION_LOG_LEVEL_ERROR)
    set(TFM_PARTITION_LOG_LEVEL "LOG_LEVEL_ERROR")
  elseif(CONFIG_TFM_PARTITION_LOG_LEVEL_SILENCE OR CONFIG_TFM_LOG_LEVEL_SILENCE)
    set(TFM_PARTITION_LOG_LEVEL "LOG_LEVEL_NONE")
  endif()

  if(DEFINED TFM_PARTITION_LOG_LEVEL)
    list(APPEND TFM_CMAKE_ARGS -DTFM_PARTITION_LOG_LEVEL=${TFM_PARTITION_LOG_LEVEL})
  endif()

  if(CONFIG_TFM_SPM_LOG_LEVEL_DEBUG)
    set(TFM_SPM_LOG_LEVEL "LOG_LEVEL_VERBOSE")
  elseif(CONFIG_TFM_SPM_LOG_LEVEL_INFO)
    set(TFM_SPM_LOG_LEVEL "LOG_LEVEL_INFO")
  elseif(CONFIG_TFM_SPM_LOG_LEVEL_ERROR)
    set(TFM_SPM_LOG_LEVEL "LOG_LEVEL_ERROR")
  elseif(CONFIG_TFM_SPM_LOG_LEVEL_SILENCE OR CONFIG_TFM_LOG_LEVEL_SILENCE)
    set(TFM_SPM_LOG_LEVEL "LOG_LEVEL_NONE")
  endif()

  if(DEFINED TFM_SPM_LOG_LEVEL)
    list(APPEND TFM_CMAKE_ARGS -DTFM_SPM_LOG_LEVEL=${TFM_SPM_LOG_LEVEL})
  endif()

  if(CONFIG_TFM_SECURE_UART)
    list(APPEND TFM_CMAKE_ARGS -DSECURE_UART1=1)
  else()
    list(APPEND TFM_CMAKE_ARGS -DSECURE_UART1=0)
  endif()

  set(TFM_BINARY_DIR ${CMAKE_BINARY_DIR}/tfm)

  set(TFM_INTERFACE_SOURCE_DIR   ${TFM_BINARY_DIR}/api_ns/interface/src)
  set(TFM_INTERFACE_INCLUDE_DIR  ${TFM_BINARY_DIR}/api_ns/interface/include)
  set(TFM_INTERFACE_LIB_DIR      ${TFM_BINARY_DIR}/api_ns/interface/lib)

  if(CONFIG_TFM_BL2)
    set(BL2_ELF_FILE ${TFM_BINARY_DIR}/bin/bl2.elf)
    set(BL2_BIN_FILE ${TFM_BINARY_DIR}/bin/bl2.bin)
    set(BL2_HEX_FILE ${TFM_BINARY_DIR}/bin/bl2.hex)
    if(CONFIG_TFM_BL1)
      set(BL2_SIGNED_BIN_FILE ${TFM_BINARY_DIR}/bin/bl2_signed.bin)
      set(BL2_SIGNED_HEX_FILE ${TFM_BINARY_DIR}/bin/bl2_signed.hex)
    endif()
  endif()
  set(TFM_S_ELF_FILE ${TFM_BINARY_DIR}/bin/tfm_s.elf)
  set(TFM_S_BIN_FILE ${TFM_BINARY_DIR}/bin/tfm_s.bin)
  set(TFM_S_HEX_FILE ${TFM_BINARY_DIR}/bin/tfm_s.hex)
  set(TFM_NS_BIN_FILE ${CMAKE_BINARY_DIR}/tfm_ns/bin/tfm_ns.bin)
  set(TFM_NS_HEX_FILE ${CMAKE_BINARY_DIR}/tfm_ns/bin/tfm_ns.hex)
  set(TFM_S_SIGNED_BIN_FILE ${TFM_BINARY_DIR}/bin/tfm_s_signed.bin)
  set(TFM_NS_SIGNED_BIN_FILE ${TFM_BINARY_DIR}/bin/tfm_ns_signed.bin)
  set(TFM_S_NS_SIGNED_BIN_FILE ${TFM_BINARY_DIR}/bin/tfm_s_ns_signed.bin)

  set(BUILD_BYPRODUCTS
    ${PSA_TEST_VAL_FILE}
    ${PSA_TEST_PAL_FILE}
    ${PSA_TEST_COMBINE_FILE}
    ${BL2_ELF_FILE}
    ${BL2_BIN_FILE}
    ${BL2_HEX_FILE}
    $<$<BOOL:${CONFIG_TFM_BL1}>:${BL2_SIGNED_BIN_FILE}>
    $<$<BOOL:${CONFIG_TFM_BL1}>:${BL2_SIGNED_HEX_FILE}>
    ${TFM_S_ELF_FILE}
    ${TFM_S_BIN_FILE}
    ${TFM_S_HEX_FILE}
    ${TFM_S_SIGNED_BIN_FILE}
    ${TFM_S_NS_SIGNED_BIN_FILE}

    ${TFM_INTERFACE_LIB_DIR}/s_veneers.o

    ${TFM_INTERFACE_SOURCE_DIR}/tfm_attest_api.c
    ${TFM_INTERFACE_SOURCE_DIR}/tfm_crypto_api.c
    ${TFM_INTERFACE_SOURCE_DIR}/tfm_fwu_api.c
    ${TFM_INTERFACE_SOURCE_DIR}/tfm_its_api.c
    ${TFM_INTERFACE_SOURCE_DIR}/tfm_platform_api.c
    ${TFM_INTERFACE_SOURCE_DIR}/tfm_ps_api.c
    ${TFM_INTERFACE_SOURCE_DIR}/tfm_tz_psa_ns_api.c

    # Specific to nordic platform
    ${TFM_INTERFACE_SOURCE_DIR}/tfm_ioctl_core_ns_api.c
    )

  # Get the toolchain variant
  # TODO: Add support for cross-compile toolchain variant
  # TODO: Enforce GCC version check against TF-M compiler requirements
  if(${ZEPHYR_TOOLCHAIN_VARIANT} STREQUAL "zephyr")
    if(${TOOLCHAIN_VARIANT_COMPILER} STREQUAL "gnu")
      set(TFM_TOOLCHAIN_FILE "toolchain_GNUARM.cmake")
      set(TFM_TOOLCHAIN_PREFIX "arm-zephyr-eabi")
      set(TFM_TOOLCHAIN_PATH ${ZEPHYR_SDK_INSTALL_DIR}/gnu/arm-zephyr-eabi/bin)
    elseif(${TOOLCHAIN_VARIANT_COMPILER} STREQUAL "llvm")
      set(TFM_TOOLCHAIN_FILE "toolchain_ATFE.cmake")
      set(TFM_TOOLCHAIN_PREFIX "arm-none-eabi")
      set(TFM_TOOLCHAIN_PATH ${ZEPHYR_SDK_INSTALL_DIR}/llvm/bin)
    else()
      message(FATAL_ERROR "Unsupported TOOLCHAIN_VARIANT_COMPILER: ${TOOLCHAIN_VARIANT_COMPILER}")
    endif()
  elseif(${ZEPHYR_TOOLCHAIN_VARIANT} STREQUAL "gnuarmemb")
    set(TFM_TOOLCHAIN_FILE "toolchain_GNUARM.cmake")
    set(TFM_TOOLCHAIN_PREFIX "arm-none-eabi")
    set(TFM_TOOLCHAIN_PATH ${GNUARMEMB_TOOLCHAIN_PATH}/bin)
  else()
    message(FATAL_ERROR "Unsupported ZEPHYR_TOOLCHAIN_VARIANT: ${ZEPHYR_TOOLCHAIN_VARIANT}")
  endif()

  if(CONFIG_TFM_PARTITION_INITIAL_ATTESTATION AND
     (CONFIG_TFM_QCBOR_PATH STREQUAL "" OR CONFIG_TFM_T_COSE_PATH STREQUAL ""))
    message(FATAL_ERROR "CONFIG_TFM_PARTITION_INITIAL_ATTESTATION is not available "
      "with TF-M due to licensing issues with a dependent library. This "
      "restriction will be removed once licensing issues have been resolved."
      )
  endif()

  if(CONFIG_TFM_ZEPHYR_4_2_COMPATIBILITY)
    list(APPEND TFM_CMAKE_ARGS -DPROFILE_DEFINITION_LARGE=ON)
  endif()

  string(REPLACE "toolchain" "toolchain_ns" TFM_TOOLCHAIN_NS_FILE ${TFM_TOOLCHAIN_FILE})

  if(CONFIG_BOARD_MAX32657EVKIT_MAX32657_NS OR CONFIG_BOARD_MAX32658EVKIT_MAX32658_NS)
    # Supply path to hal_adi for TF-M build
    list(APPEND TFM_CMAKE_ARGS -DHAL_ADI_PATH=${ZEPHYR_ADI_MODULE_DIR})
  endif()

  if(CONFIG_TFM_MCUBOOT_DATA_SHARING)
    list(APPEND TFM_CMAKE_ARGS -DMCUBOOT_DATA_SHARING=ON)
  endif()

  if(CONFIG_FPU AND CONFIG_FP_HARDABI)
    list(APPEND TFM_CMAKE_ARGS -DCONFIG_TFM_ENABLE_FP=ON)
    # Note: This is not a cmake option in TF-M.
    # This should be specified by the platform in preload.cmake
    # This works as a workaround for the platforms that do not have this.
    list(APPEND TFM_CMAKE_ARGS -DCONFIG_TFM_FP_ARCH=${FPU_FOR_${GCC_M_CPU}})
  else()
    list(APPEND TFM_CMAKE_ARGS -DCONFIG_TFM_ENABLE_FP=OFF)
  endif()

  list(APPEND TFM_CMAKE_ARGS -DTFM_TESTS_REVISION_CHECKS=OFF)

  if(CONFIG_SOC_SERIES_MPS3 OR CONFIG_SOC_SERIES_MPS4)
    list(APPEND TFM_CMAKE_ARGS -DETHOS_DRIVER_PATH=${ZEPHYR_HAL_ETHOS_U_MODULE_DIR})
  endif()

  if(CONFIG_TFM_STM32_FLASH_LAYOUT_BEGIN_OFFSET)
    list(APPEND TFM_CMAKE_ARGS
      -DSTM32_FLASH_LAYOUT_BEGIN_OFFSET=${CONFIG_TFM_STM32_FLASH_LAYOUT_BEGIN_OFFSET}
    )
  endif()

  if(CONFIG_TFM_INSTALL_TF_PSA_CRYPTO_HEADERS)
    # The PSA Crypto client headers are the ones installed by TF-M. TF-M
    # exports the matching configuration through its "psa_crypto_config" CMake
    # target, but Zephyr does not consume TF-M's CMake targets, so set the same
    # definitions here.
    zephyr_compile_definitions(
      TFM_PSA_CRYPTO_CLIENT_ONLY
      TF_PSA_CRYPTO_CONFIG_FILE="${TFM_INTERFACE_INCLUDE_DIR}/mbedtls/tf_psa_crypto_config.h"
    )
  else()
    list(APPEND TFM_CMAKE_ARGS -DTFM_INSTALL_TF_PSA_CRYPTO_HEADERS=OFF)
  endif()

  # Allow the Non-Secure application to use TF-M's exported target/project
  # configuration headers, keeping its configuration consistent with the
  # Secure image. The TF-M Non-Secure regression tests rely on this.
  if(CONFIG_TFM_INCLUDE_TARGET_CONFIG_HEADER_FILE)
    zephyr_compile_definitions(
      TARGET_CONFIG_HEADER_FILE=\"${TFM_INTERFACE_INCLUDE_DIR}/config_tfm_target.h\"
    )
  endif()
  if(CONFIG_TFM_INCLUDE_PROJECT_CONFIG_HEADER_FILE)
    zephyr_compile_definitions(
      PROJECT_CONFIG_HEADER_FILE=\"${TFM_INTERFACE_INCLUDE_DIR}/config_tfm_project.h\"
    )
  endif()

  # Prevent TF-M's CMake build system from signing images.
  # Zephyr does not follow the official TF-M build pattern [1] and instead it
  # reimplements some steps including the signature. This is done below through
  # the "wrapper.py" Python script.
  # As a consequence we don't want TF-M to sign images.
  # [1]: https://tf-m.docs.trustedfirmware.org/en/latest/getting_started/index.html#build-an521-regression-sample
  list(APPEND TFM_CMAKE_ARGS -DPLATFORM_DEFAULT_IMAGE_SIGNING=OFF)
  list(APPEND TFM_CMAKE_ARGS -DTFM_MERGE_HEX_FILES=OFF)
  # This is Zephyr's custom addition to TF-M build system. We need TF-M to
  # keep generating a couple of object files which are required to sign
  # images.
  list(APPEND TFM_CMAKE_ARGS -DTFM_CREATE_SIGNING_LAYOUT_OBJECTS=ON)

  # TF-M sets up its own toolchain and does not inherit the compiler launcher
  # of the Zephyr build.
  if(CCACHE)
    list(APPEND TFM_CMAKE_ARGS
      -DCMAKE_C_COMPILER_LAUNCHER=${CCACHE}
      -DCMAKE_C_LINKER_LAUNCHER=${CCACHE}
      -DCMAKE_CXX_COMPILER_LAUNCHER=${CCACHE}
      -DCMAKE_CXX_LINKER_LAUNCHER=${CCACHE}
    )
  endif()

  file(MAKE_DIRECTORY ${TFM_BINARY_DIR})
  add_custom_target(tfm_cmake
    DEPENDS ${TFM_BINARY_DIR}/CMakeCache.txt
  )
  add_custom_command(
    OUTPUT ${TFM_BINARY_DIR}/CMakeCache.txt
    COMMAND ${CMAKE_COMMAND}
      -G${CMAKE_GENERATOR}
      -DTFM_TOOLCHAIN_FILE=${ZEPHYR_TRUSTED_FIRMWARE_M_MODULE_DIR}/${TFM_TOOLCHAIN_FILE}
      -DCMAKE_PROGRAM_PATH=${TFM_TOOLCHAIN_PATH}
      -DCROSS_COMPILE=${TFM_TOOLCHAIN_PREFIX}
      -DCMAKE_BUILD_TYPE=${TFM_CMAKE_BUILD_TYPE}
      -DTFM_PLATFORM=${CONFIG_TFM_BOARD}
      -DCONFIG_TFM_BUILD_LOG_QUIET=ON
      -DCONFIG_TFM_MEMORY_USAGE_QUIET=OFF
      -DPython3_EXECUTABLE=${Python3_EXECUTABLE}
      ${TFM_CMAKE_ARGS}
      $<GENEX_EVAL:$<TARGET_PROPERTY:zephyr_property_target,TFM_CMAKE_OPTIONS>>
      -DTF_PSA_CRYPTO_PATH=${ZEPHYR_TF_PSA_CRYPTO_MODULE_DIR}
      -DCMSIS_PATH=${ZEPHYR_CMSIS_6_MODULE_DIR}
      ${ZEPHYR_TRUSTED_FIRMWARE_M_MODULE_DIR}
    WORKING_DIRECTORY ${TFM_BINARY_DIR}
    COMMAND_EXPAND_LISTS
  )

  include(ExternalProject)

  if(${CMAKE_HOST_SYSTEM_NAME} STREQUAL Windows)
    # Set number of parallel jobs for TF-M build to 1.
    # In some circumstances it has been experienced that building TF-M with
    # multiple parallel jobs then `permission denied` may occur. Root cause on
    # Windows has not been identified but current suspicion is around folder /
    # file lock mechanism. To ensure correct behaviour in all cases, limit
    # number of parallel jobs to 1.
    set(PARALLEL_JOBS -j 1)
  else()
    # Leave PARALLEL_JOBS unset and use the default number of
    # threads. Which is num_cores+2 on Ninja and MAKEFLAGS with Make.
  endif()

  set(tfm_image_info MAP "name: tfm, source-dir: ${ZEPHYR_TRUSTED_FIRMWARE_M_MODULE_DIR}")
  build_info(images VALUE ${tfm_image_info})

  ExternalProject_Add(
    tfm
    SOURCE_DIR ${ZEPHYR_TRUSTED_FIRMWARE_M_MODULE_DIR}
    BINARY_DIR ${TFM_BINARY_DIR}
    CONFIGURE_COMMAND ""
    BUILD_COMMAND ${CMAKE_COMMAND} --build . ${PARALLEL_JOBS}
    INSTALL_COMMAND ${CMAKE_COMMAND} --install .
    BUILD_ALWAYS True
    USES_TERMINAL_BUILD True
    DEPENDS tfm_cmake
    BUILD_BYPRODUCTS ${BUILD_BYPRODUCTS}
  )

  # Set TFM binary directory as target property on 'tfm'
  # This is the root of all TFM build artifacts.
  set_target_properties(tfm PROPERTIES TFM_BINARY_DIR ${TFM_BINARY_DIR})

  # Set TFM toolchain properties on 'tfm'
  set_target_properties(tfm PROPERTIES TFM_TOOLCHAIN_NS_FILE ${TFM_TOOLCHAIN_NS_FILE})
  set_target_properties(tfm PROPERTIES TFM_TOOLCHAIN_PREFIX  ${TFM_TOOLCHAIN_PREFIX})
  set_target_properties(tfm PROPERTIES TFM_TOOLCHAIN_PATH    ${TFM_TOOLCHAIN_PATH})

  # Set BL2 (MCUboot) executable file paths as target properties on 'tfm'
  # These files are produced by the TFM build system.
  if(CONFIG_TFM_BL2)
    set_target_properties(tfm PROPERTIES
      BL2_ELF_FILE ${BL2_ELF_FILE}
      BL2_BIN_FILE ${BL2_BIN_FILE}
      BL2_HEX_FILE ${BL2_HEX_FILE}
      )
      if(CONFIG_TFM_BL1)
        set_target_properties(tfm PROPERTIES BL2_SIGNED_BIN_FILE ${BL2_SIGNED_BIN_FILE})
        set_target_properties(tfm PROPERTIES BL2_SIGNED_HEX_FILE ${BL2_SIGNED_HEX_FILE})
      endif()
  endif()

  # Set TF-M S/NS executable file paths as target properties on 'tfm'
  # These files are produced by the TF-M build system.
  # Note that the Nonsecure FW is replaced by the Zephyr app in regular Zephyr
  # builds.
  set_target_properties(tfm PROPERTIES
    # TF-M Secure FW (unsigned)
    TFM_S_ELF_FILE ${TFM_S_ELF_FILE}
    TFM_S_BIN_FILE ${TFM_S_BIN_FILE}
    TFM_S_HEX_FILE ${TFM_S_HEX_FILE}
    # TF-M Nonsecure FW (unsigned)
    TFM_NS_BIN_FILE ${TFM_NS_BIN_FILE}
    TFM_NS_HEX_FILE ${TFM_NS_HEX_FILE}
    # The below signed files are not produced by a regular Zephyr build. Zephyr
    # signs images itself through the post-build commands (with
    # PLATFORM_DEFAULT_IMAGE_SIGNING=OFF), so TF-M only generates them when it
    # performs the signing, e.g. in the tfm_psa_test sample.
    # TF-M Secure FW (signed or signed+encrypted)
    TFM_S_SIGNED_BIN_FILE ${TFM_S_SIGNED_BIN_FILE}
    # TF-M Nonsecure FW (signed or signed+encrypted)
    TFM_NS_SIGNED_BIN_FILE ${TFM_NS_SIGNED_BIN_FILE}
    # Merged TF-M Secure/Nonsecure FW (signed or signed+encrypted)
    TFM_S_NS_SIGNED_BIN_FILE ${TFM_S_NS_SIGNED_BIN_FILE}
    )

  if(NOT CONFIG_TFM_USE_NS_APP)
    zephyr_library_named(tfm_api)

    zephyr_library_sources(
      src/zephyr_tfm_log.c
      interface/interface.c
      )

    # A dependency on tfm_s.hex for zephyr.elf will not cause a Zephyr re-link when
    # tfm_s.hex is updated, as the hex is not a direct input on the executable.
    # Instead we establish a source file dependency which ensures that tfm_api is
    # updated when there are changes in tfm itself, this again will trigger an re-link
    # of Zephyr.elf.
    set_property(SOURCE interface/interface.c APPEND PROPERTY OBJECT_DEPENDS ${TFM_S_HEX_FILE})

    # Non-Secure interface to request system reboot
    if(CONFIG_TFM_PARTITION_PLATFORM AND NOT CONFIG_TFM_PARTITION_PLATFORM_CUSTOM_REBOOT)
      zephyr_library_sources(src/reboot.c)
    endif()

    zephyr_library_sources_ifdef(CONFIG_TFM_PARTITION_PLATFORM                 ${TFM_INTERFACE_SOURCE_DIR}/tfm_platform_api.c)
    zephyr_library_sources_ifdef(CONFIG_TFM_PARTITION_PROTECTED_STORAGE        ${TFM_INTERFACE_SOURCE_DIR}/tfm_ps_api.c)
    zephyr_library_sources_ifdef(CONFIG_TFM_PARTITION_INTERNAL_TRUSTED_STORAGE ${TFM_INTERFACE_SOURCE_DIR}/tfm_its_api.c)
    zephyr_library_sources_ifdef(CONFIG_TFM_PARTITION_CRYPTO                   ${TFM_INTERFACE_SOURCE_DIR}/tfm_crypto_api.c)
    zephyr_library_sources_ifdef(CONFIG_TFM_PARTITION_INITIAL_ATTESTATION      ${TFM_INTERFACE_SOURCE_DIR}/tfm_attest_api.c)
    zephyr_library_sources_ifdef(CONFIG_TFM_PARTITION_FIRMWARE_UPDATE          ${TFM_INTERFACE_SOURCE_DIR}/tfm_fwu_api.c)

    zephyr_library_sources(${TFM_INTERFACE_SOURCE_DIR}/tfm_tz_psa_ns_api.c)

    if(CONFIG_SOC_FAMILY_NORDIC_NRF)
      zephyr_library_sources_ifdef(CONFIG_TFM_PARTITION_PLATFORM               ${TFM_INTERFACE_SOURCE_DIR}/tfm_ioctl_core_ns_api.c)
    endif()

    # TFM_INTERFACE_INCLUDE_DIR is already added to zephyr_interface below
    zephyr_library_include_directories(
      ${TFM_INTERFACE_INCLUDE_DIR}/crypto_keys
    )

    zephyr_library_link_libraries(
      ${TFM_INTERFACE_LIB_DIR}/s_veneers.o
    )
  endif(NOT CONFIG_TFM_USE_NS_APP)

  # Add interface include directory (exported by TF-M) to zephyr_interface
  zephyr_include_directories(
    ${TFM_INTERFACE_INCLUDE_DIR}
  )

  # Ensure that the generated syscall include headers of Zephyr are available to TF-M
  # because some platforms might use the same source files for both builds.
  add_dependencies(tfm syscall_list_h_target)

  # To ensure that generated include files are created before they are used.
  add_dependencies(zephyr_interface tfm)

  if(CONFIG_TFM_BL2)
    set(PREPROCESSED_FILE_S "${TFM_BINARY_DIR}/bl2/ext/mcuboot/CMakeFiles/signing_layout_s.dir/signing_layout_s.o")
    set(PREPROCESSED_FILE_S_NS "${TFM_BINARY_DIR}/bl2/ext/mcuboot/CMakeFiles/signing_layout_s.dir/signing_layout_s_ns.o")
    set(PREPROCESSED_FILE_NS "${TFM_BINARY_DIR}/bl2/ext/mcuboot/CMakeFiles/signing_layout_ns.dir/signing_layout_ns.o")
    set(TFM_MCUBOOT_DIR "${ZEPHYR_TRUSTED_FIRMWARE_M_MODULE_DIR}/bl2/ext/mcuboot")
  endif()

  if(DEFINED TFM_HEX_BASE_ADDRESS_S)
    set(HEX_ADDR_ARGS_S "--hex-addr=${TFM_HEX_BASE_ADDRESS_S}")
  endif()

  if(DEFINED TFM_HEX_BASE_ADDRESS_NS)
    set(HEX_ADDR_ARGS_NS "--hex-addr=${TFM_HEX_BASE_ADDRESS_NS}")
  endif()

  if(CONFIG_TFM_BL2)
    set(image_alignment 1)
    set(flash_write_block_size 1)
    set(flash_erase_block_size 1)

    dt_chosen(chosen_flash PROPERTY "zephyr,flash")
    if(DEFINED chosen_flash AND chosen_flash)
      dt_prop(flash_write_block_size PATH ${chosen_flash} PROPERTY write-block-size)
      dt_prop(flash_erase_block_size PATH ${chosen_flash} PROPERTY erase-block-size)
    else()
      message(WARNING
        "The 'zephyr,flash' chosen property is not defined!
        Using flash_write_block_size and flash_erase_block_size default values
        that may differ from TF-M board definitions resulting in invalid signatures."
        )
    endif()

    # The alignment is determined by the minimal amount of bytes necessary to
    # be written in the flash sector. Ex., assuming that the sector erase
    # operation is 1KiB and, on that sector, the minimum amount of bytes that
    # must be written is 8 bytes then the alignment is 8.
    #
    # Current MCUboot maximum alignment is 32 bytes.
    if(flash_write_block_size GREATER 0)
      if(flash_write_block_size GREATER 32)
        message(WARNING
          "imgtool max alignment is 32 and current value is ${flash_write_block_size}.
          Keep default image alignment of 1."
          )
      else()
        set(image_alignment ${flash_write_block_size})
      endif()
    endif()

    # Calculate the maximum number of sectors necessary to store the image.
    dt_nodelabel(s_partition_node NODELABEL "slot0_partition" REQUIRED)
    dt_nodelabel(ns_partition_node NODELABEL "slot0_ns_partition" REQUIRED)
    dt_reg_size(s_partition_size PATH ${s_partition_node})
    dt_reg_size(ns_partition_size PATH ${ns_partition_node})
    math(EXPR S_MAX_SECTORS "${s_partition_size} / ${flash_erase_block_size}")
    math(EXPR NS_MAX_SECTORS "${ns_partition_size} / ${flash_erase_block_size}")
    if(CONFIG_TFM_MCUBOOT_IMAGE_NUMBER STREQUAL "1")
      math(EXPR S_NS_MAX_SECTORS "${S_MAX_SECTORS} + ${NS_MAX_SECTORS}")
    else()
      if(${S_MAX_SECTORS} GREATER ${NS_MAX_SECTORS})
        set(S_NS_MAX_SECTORS ${S_MAX_SECTORS})
      else()
        set(S_NS_MAX_SECTORS ${NS_MAX_SECTORS})
      endif()
    endif()
  endif()

  function(tfm_sign OUT_ARG)
    set(options HEADER TRAILER CONFIRM ENCRYPT)
    set(oneValueArgs SUFFIX MAX_SECTORS INPUT_FILE OUTPUT_FILE)
    set(multiValueArgs "")

    cmake_parse_arguments(
      TFM_SIGN_ARG
      "${options}"
      "${oneValueArgs}"
      "${multiValueArgs}"
      ${ARGN}
    )

    if(NOT DEFINED TFM_SIGN_ARG_SUFFIX OR
      NOT DEFINED TFM_SIGN_ARG_INPUT_FILE OR
      NOT DEFINED TFM_SIGN_ARG_OUTPUT_FILE)
        message(FATAL_ERROR "SUFFIX, INPUT_FILE and OUTPUT_FILE are required arguments")
    endif()

    set(pad_args "")
    if(TFM_SIGN_ARG_HEADER AND TFM_SIGN_ARG_TRAILER)
      set(pad_args --pad --pad-header)
    elseif(TFM_SIGN_ARG_HEADER)
      set(pad_args --pad-header)
    elseif(TFM_SIGN_ARG_TRAILER)
      set(pad_args --pad)
    endif()

    set(confirm "")
    if(TFM_SIGN_ARG_CONFIRM)
      set(confirm --confirm)
    endif()

    # Secure + Non-secure images are signed the same way as a secure only
    # build, but with a different layout file.
    set(layout_file ${PREPROCESSED_FILE_${TFM_SIGN_ARG_SUFFIX}})
    if(TFM_SIGN_ARG_SUFFIX STREQUAL "S_NS")
      set(TFM_SIGN_ARG_SUFFIX "S")
    endif()

    set(encrypt "")
    if(TFM_SIGN_ARG_ENCRYPT)
      set(encrypt -E ${CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_FILE}
                  -L ${CONFIG_TFM_MCUBOOT_ENCRYPTION_KEY_LEN})
    endif()

    set(${OUT_ARG}
      # Add the MCUBoot script to the path so that if there is a version of imgtool in there then
      # it gets used over the system imgtool. Used so that imgtool from upstream
      # mcuboot is preferred over system imgtool
      ${CMAKE_COMMAND} -E env PYTHONPATH=${ZEPHYR_MCUBOOT_MODULE_DIR}/scripts
      ${PYTHON_EXECUTABLE} ${TFM_MCUBOOT_DIR}/scripts/wrapper.py
      --layout ${layout_file}
      -k ${CONFIG_TFM_KEY_FILE_${TFM_SIGN_ARG_SUFFIX}}
      ${encrypt}
      --public-key-format ${TFM_PUBLIC_KEY_FORMAT}
      --align ${image_alignment}
      --max-sectors ${TFM_SIGN_ARG_MAX_SECTORS}
      -v ${CONFIG_TFM_IMAGE_VERSION_${TFM_SIGN_ARG_SUFFIX}}
      ${pad_args}
      ${confirm}
      ${HEX_ADDR_ARGS_${TFM_SIGN_ARG_SUFFIX}}
      ${ADD_${TFM_SIGN_ARG_SUFFIX}_IMAGE_MIN_VER}
      -s ${CONFIG_TFM_IMAGE_SECURITY_COUNTER}
      --measured-boot-record
      -H ${CONFIG_ROM_START_OFFSET}
      ${TFM_SIGN_ARG_INPUT_FILE}
      ${TFM_SIGN_ARG_OUTPUT_FILE}
      PARENT_SCOPE)
  endfunction()

  set(MERGED_HEX_FILE ${CMAKE_BINARY_DIR}/zephyr/tfm_merged.hex)
  set(MERGED_BIN_FILE ${CMAKE_BINARY_DIR}/zephyr/tfm_merged.bin)
  set(S_NS_SIGNED_CONFIRMED_HEX_FILE ${CMAKE_BINARY_DIR}/zephyr/tfm_s_zephyr_ns_confirmed_signed.hex)
  set(S_NS_HEX_FILE ${CMAKE_BINARY_DIR}/zephyr/tfm_s_zephyr_ns.hex)
  set(S_NS_SIGNED_HEX_FILE ${CMAKE_BINARY_DIR}/zephyr/tfm_s_zephyr_ns_signed.hex)
  set(S_NS_SIGNED_BIN_FILE ${CMAKE_BINARY_DIR}/zephyr/tfm_s_zephyr_ns_signed.bin)
  set(NS_SIGNED_HEX_FILE ${CMAKE_BINARY_DIR}/zephyr/zephyr_ns_signed.hex)
  set(S_SIGNED_HEX_FILE ${CMAKE_BINARY_DIR}/zephyr/tfm_s_signed.hex)
  set(NS_SIGNED_BIN_FILE ${CMAKE_BINARY_DIR}/zephyr/zephyr_ns_signed.bin)
  set(S_SIGNED_BIN_FILE ${CMAKE_BINARY_DIR}/zephyr/tfm_s_signed.bin)
  # Only the update images exist in an encrypted variant: BL2 decrypts an image
  # while moving it from the secondary to the primary slot, so an encrypted
  # image flashed to the primary slot would fail validation.
  set(S_NS_SIGNED_ENCRYPTED_BIN_FILE
    ${CMAKE_BINARY_DIR}/zephyr/tfm_s_zephyr_ns_signed_encrypted.bin)
  set(NS_SIGNED_ENCRYPTED_BIN_FILE ${CMAKE_BINARY_DIR}/zephyr/zephyr_ns_signed_encrypted.bin)
  set(S_SIGNED_ENCRYPTED_BIN_FILE ${CMAKE_BINARY_DIR}/zephyr/tfm_s_signed_encrypted.bin)

  if(CONFIG_TFM_USE_NS_APP)
    # Use the TF-M NS binary as the Non-Secure application firmware image
    set(NS_HEX_APP_FILE $<TARGET_PROPERTY:tfm,TFM_NS_HEX_FILE>)
    set(NS_BIN_APP_FILE $<TARGET_PROPERTY:tfm,TFM_NS_BIN_FILE>)
  else()
    # Use the Zephyr binary as the Non-Secure application firmware image
    set(NS_HEX_APP_FILE ${CMAKE_BINARY_DIR}/zephyr/${KERNEL_HEX_NAME})
    set(NS_BIN_APP_FILE ${CMAKE_BINARY_DIR}/zephyr/${KERNEL_BIN_NAME})
  endif()

  if(NOT CONFIG_TFM_BL2)
    # Default: use unsigned TF-M secure image for merging
    set(TFM_S_MERGE_HEX_FILE $<TARGET_PROPERTY:tfm,TFM_S_HEX_FILE>)

    # A platform (SoC/board) may need to post-process the secure and
    # non-secure images (for example, extra signing) and produce the
    # merged image itself. When it opts in by selecting the Kconfig option
    # CONFIG_TFM_PLATFORM_HANDLES_MERGE, skip the default merge below.
    if(NOT CONFIG_TFM_PLATFORM_HANDLES_MERGE)
      # Merge tfm_s and zephyr (NS) image to a single binary.
      set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
        COMMAND ${PYTHON_EXECUTABLE} ${ZEPHYR_BASE}/scripts/build/mergehex.py
          -o ${MERGED_HEX_FILE}
          ${TFM_S_MERGE_HEX_FILE}
          ${NS_HEX_APP_FILE}
      )

      set_property(GLOBAL APPEND PROPERTY extra_post_build_byproducts
        ${MERGED_HEX_FILE}
      )
    endif()

  elseif(CONFIG_TFM_MCUBOOT_IMAGE_NUMBER STREQUAL "1")
    tfm_sign(sign_cmd_s_ns_confirm_hex SUFFIX "S_NS"
      HEADER TRAILER CONFIRM MAX_SECTORS ${S_NS_MAX_SECTORS}
      INPUT_FILE ${S_NS_HEX_FILE} OUTPUT_FILE ${S_NS_SIGNED_CONFIRMED_HEX_FILE})
    tfm_sign(sign_cmd_s_ns_hex SUFFIX "S_NS"
      HEADER MAX_SECTORS ${S_NS_MAX_SECTORS}
      INPUT_FILE ${S_NS_HEX_FILE} OUTPUT_FILE ${S_NS_SIGNED_HEX_FILE})
    if(CONFIG_TFM_MCUBOOT_ENCRYPTION)
      tfm_sign(sign_cmd_s_ns_encrypted_bin SUFFIX "S_NS"
        HEADER ENCRYPT MAX_SECTORS ${S_NS_MAX_SECTORS}
        INPUT_FILE ${S_NS_HEX_FILE} OUTPUT_FILE ${S_NS_SIGNED_ENCRYPTED_BIN_FILE})
    endif()

    set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
      COMMAND ${PYTHON_EXECUTABLE} ${ZEPHYR_BASE}/scripts/build/mergehex.py
        -o ${S_NS_HEX_FILE}
        $<TARGET_PROPERTY:tfm,TFM_S_HEX_FILE>
        ${NS_HEX_APP_FILE}

      COMMAND ${sign_cmd_s_ns_confirm_hex}

      COMMAND ${PYTHON_EXECUTABLE} ${ZEPHYR_BASE}/scripts/build/mergehex.py
        -o ${MERGED_HEX_FILE}
        $<$<BOOL:${CONFIG_TFM_BL1}>:$<TARGET_PROPERTY:tfm,BL2_SIGNED_HEX_FILE>>
        $<$<NOT:$<BOOL:${CONFIG_TFM_BL1}>>:$<TARGET_PROPERTY:tfm,BL2_HEX_FILE>>
        ${S_NS_SIGNED_CONFIRMED_HEX_FILE}

      COMMAND ${CMAKE_OBJCOPY} --input-target=ihex --output-target=binary ${MERGED_HEX_FILE} ${MERGED_BIN_FILE}
    )

    set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
      COMMAND ${sign_cmd_s_ns_hex}

      COMMAND ${CMAKE_OBJCOPY} --input-target=ihex --output-target=binary ${S_NS_SIGNED_HEX_FILE} ${S_NS_SIGNED_BIN_FILE}
    )

    if(CONFIG_TFM_MCUBOOT_ENCRYPTION)
      set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
        COMMAND ${sign_cmd_s_ns_encrypted_bin}
      )
    endif()

    set_property(GLOBAL APPEND PROPERTY extra_post_build_byproducts
      ${S_NS_SIGNED_CONFIRMED_HEX_FILE}
      ${S_NS_HEX_FILE}
      ${S_NS_SIGNED_HEX_FILE}
      ${S_NS_SIGNED_BIN_FILE}
      ${MERGED_HEX_FILE}
      ${MERGED_BIN_FILE}
    )

    if(CONFIG_TFM_MCUBOOT_ENCRYPTION)
      set_property(GLOBAL APPEND PROPERTY extra_post_build_byproducts
        ${S_NS_SIGNED_ENCRYPTED_BIN_FILE}
      )
    endif()

  else()
    if(CONFIG_TFM_USE_NS_APP)
      tfm_sign(sign_cmd_ns_hex SUFFIX "NS"
        HEADER TRAILER CONFIRM MAX_SECTORS ${S_NS_MAX_SECTORS}
        INPUT_FILE ${NS_HEX_APP_FILE}
        OUTPUT_FILE ${NS_SIGNED_HEX_FILE})
      tfm_sign(sign_cmd_ns_bin SUFFIX "NS"
        HEADER TRAILER MAX_SECTORS ${S_NS_MAX_SECTORS}
        INPUT_FILE ${NS_BIN_APP_FILE}
        OUTPUT_FILE ${NS_SIGNED_BIN_FILE})
      if(CONFIG_TFM_MCUBOOT_ENCRYPTION)
        tfm_sign(sign_cmd_ns_encrypted_bin SUFFIX "NS"
          HEADER TRAILER ENCRYPT MAX_SECTORS ${S_NS_MAX_SECTORS}
          INPUT_FILE ${NS_BIN_APP_FILE}
          OUTPUT_FILE ${NS_SIGNED_ENCRYPTED_BIN_FILE})
      endif()
    else()
      tfm_sign(sign_cmd_ns_hex SUFFIX "NS"
        TRAILER CONFIRM MAX_SECTORS ${S_NS_MAX_SECTORS}
        INPUT_FILE ${NS_HEX_APP_FILE}
        OUTPUT_FILE ${NS_SIGNED_HEX_FILE})
      tfm_sign(sign_cmd_ns_bin SUFFIX "NS"
        MAX_SECTORS ${S_NS_MAX_SECTORS}
        INPUT_FILE ${NS_BIN_APP_FILE}
        OUTPUT_FILE ${NS_SIGNED_BIN_FILE})
      if(CONFIG_TFM_MCUBOOT_ENCRYPTION)
        tfm_sign(sign_cmd_ns_encrypted_bin SUFFIX "NS"
          ENCRYPT MAX_SECTORS ${S_NS_MAX_SECTORS}
          INPUT_FILE ${NS_BIN_APP_FILE}
          OUTPUT_FILE ${NS_SIGNED_ENCRYPTED_BIN_FILE})
      endif()
    endif()

    tfm_sign(sign_cmd_s_hex SUFFIX "S"
      HEADER TRAILER CONFIRM MAX_SECTORS ${S_NS_MAX_SECTORS}
      INPUT_FILE $<TARGET_PROPERTY:tfm,TFM_S_HEX_FILE>
      OUTPUT_FILE ${S_SIGNED_HEX_FILE})
    tfm_sign(sign_cmd_s_bin SUFFIX "S"
      HEADER TRAILER MAX_SECTORS ${S_NS_MAX_SECTORS}
      INPUT_FILE $<TARGET_PROPERTY:tfm,TFM_S_BIN_FILE>
      OUTPUT_FILE ${S_SIGNED_BIN_FILE})
    if(CONFIG_TFM_MCUBOOT_ENCRYPTION)
      tfm_sign(sign_cmd_s_encrypted_bin SUFFIX "S"
        HEADER TRAILER ENCRYPT MAX_SECTORS ${S_NS_MAX_SECTORS}
        INPUT_FILE $<TARGET_PROPERTY:tfm,TFM_S_BIN_FILE>
        OUTPUT_FILE ${S_SIGNED_ENCRYPTED_BIN_FILE})
    endif()

    #Create and sign for concatenated binary image, should align with the TF-M BL2
    set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
      COMMAND ${sign_cmd_ns_hex}
      COMMAND ${sign_cmd_ns_bin}
      COMMAND ${sign_cmd_s_hex}
      COMMAND ${sign_cmd_s_bin}

      COMMAND ${PYTHON_EXECUTABLE} ${ZEPHYR_BASE}/scripts/build/mergehex.py
        -o ${MERGED_HEX_FILE}
        $<$<BOOL:${CONFIG_TFM_BL1}>:$<TARGET_PROPERTY:tfm,BL2_SIGNED_HEX_FILE>>
        $<$<NOT:$<BOOL:${CONFIG_TFM_BL1}>>:$<TARGET_PROPERTY:tfm,BL2_HEX_FILE>>
        ${S_SIGNED_HEX_FILE}
        ${NS_SIGNED_HEX_FILE}
    )

    if(CONFIG_TFM_MCUBOOT_ENCRYPTION)
      set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
        COMMAND ${sign_cmd_ns_encrypted_bin}
        COMMAND ${sign_cmd_s_encrypted_bin}
      )
    endif()

    set_property(GLOBAL APPEND PROPERTY extra_post_build_byproducts
      ${S_SIGNED_HEX_FILE}
      ${S_SIGNED_BIN_FILE}
      ${NS_SIGNED_HEX_FILE}
      ${NS_SIGNED_BIN_FILE}
      ${MERGED_HEX_FILE}
    )

    if(CONFIG_TFM_MCUBOOT_ENCRYPTION)
      set_property(GLOBAL APPEND PROPERTY extra_post_build_byproducts
        ${S_SIGNED_ENCRYPTED_BIN_FILE}
        ${NS_SIGNED_ENCRYPTED_BIN_FILE}
      )
    endif()
  endif()

  if(CONFIG_TFM_DUMMY_PROVISIONING)
    message(WARNING
      "TFM_DUMMY_PROVISIONING is enabled:
      The device will be provisioned using dummy keys and is NOT secure!
      This is not suitable for production"
      )
  endif()

endif() # CONFIG_BUILD_WITH_TFM
