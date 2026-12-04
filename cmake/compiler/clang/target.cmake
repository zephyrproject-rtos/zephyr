# SPDX-License-Identifier: Apache-2.0

# Configuration for host installed clang
#

set(NOSTDINC "")

# Note that NOSYSDEF_CFLAG may be an empty string, and
# set_ifndef() does not work with empty string.
if(NOT DEFINED NOSYSDEF_CFLAG)
  set(NOSYSDEF_CFLAG -undef)
endif()

if(DEFINED TOOLCHAIN_HOME)
  set(find_program_clang_args PATHS ${TOOLCHAIN_HOME} NO_DEFAULT_PATH)
endif()

find_program(CMAKE_C_COMPILER   clang   ${find_program_clang_args})
find_program(CMAKE_CXX_COMPILER clang++ ${find_program_clang_args})
find_program(CMAKE_LLVM_COV llvm-cov ${find_program_clang_args})
set(CMAKE_GCOV "${CMAKE_LLVM_COV} gcov" CACHE FILEPATH "Path to a program.")

if(SYSROOT_DIR)
  # The toolchain has specified a sysroot dir, pass it to the compiler
  list(APPEND TOOLCHAIN_C_FLAGS "--sysroot=${SYSROOT_DIR}")
  list(APPEND TOOLCHAIN_LD_FLAGS "--sysroot=${SYSROOT_DIR}")
endif()

if(NOT "${ARCH}" STREQUAL "posix")
  include(${ZEPHYR_BASE}/cmake/gcc-m-cpu.cmake)
  include(${ZEPHYR_BASE}/cmake/gcc-m-fpu.cmake)

  if("${ARCH}" STREQUAL "arm")
    include(${ZEPHYR_BASE}/cmake/compiler/clang/target_arm.cmake)
  elseif("${ARCH}" STREQUAL "arm64")
    include(${ZEPHYR_BASE}/cmake/compiler/clang/target_arm64.cmake)
  elseif("${ARCH}" STREQUAL "hexagon")
    include(${ZEPHYR_BASE}/cmake/compiler/clang/target_hexagon.cmake)
  elseif("${ARCH}" STREQUAL "riscv")
    include(${ZEPHYR_BASE}/cmake/compiler/gcc/target_riscv.cmake)
  elseif("${ARCH}" STREQUAL "tricore")
    include(${CMAKE_CURRENT_LIST_DIR}/target_tricore.cmake)
  endif()

  foreach(file_name include/stddef.h)
    execute_process(
      COMMAND ${CMAKE_C_COMPILER} --print-file-name=${file_name}
      OUTPUT_VARIABLE _OUTPUT
      )
    get_filename_component(_OUTPUT "${_OUTPUT}" DIRECTORY)
    string(REGEX REPLACE "\n" "" _OUTPUT ${_OUTPUT})

    list(APPEND NOSTDINC ${_OUTPUT})
  endforeach()

  foreach(isystem_include_dir ${NOSTDINC})
    list(APPEND isystem_include_flags -isystem "\"${isystem_include_dir}\"")
  endforeach()

  if(CONFIG_X86)
    if(CONFIG_64BIT)
      list(APPEND TOOLCHAIN_C_FLAGS "-m64")
    else()
      list(APPEND TOOLCHAIN_C_FLAGS "-m32")
    endif()
  endif()

  # LLVM will use a default sysroot for selection of the C library. The default
  # C library sysroot was defined at built time of clang/LLVM.
  #
  # For example, LLVM for Arm comes pre-built with Picolibc, and thus no flags
  # are required for selecting Picolibc.
  #
  # Other clang/LLVM distributions may come with other pre-built C libraries.
  # clang/LLVM supports using an alternative C library, either by direct linking,
  # or by specifying '--sysroot <path>'. Sysroot can also be passed using the
  # CMake variable SYSROOT_DIR which will append the '--sysroot <path>' flags.
  #
  # LLVM for Arm provides a 'newlib.cfg' file for newlib C selection.
  # Let us support this principle by looking for a dedicated 'newlib.cfg' or
  # 'picolibc.cfg' and specify '--config <spec>.cfg' if such a file is found.
  # If no cfg-file matching the chosen C implementation, then we assume that the
  # chosen C implementation is identical to the default C library used be the
  # toolchain.
  if(CONFIG_NEWLIB_LIBC)
    file(GLOB_RECURSE newlib_cfg ${LLVM_TOOLCHAIN_PATH}/newlib.cfg)
    if(newlib_cfg)
      list(GET newlib_cfg 0 newlib_cfg)
      set_linker_property(PROPERTY c_library "--config=${newlib_cfg};-lc")
      list(APPEND CMAKE_REQUIRED_FLAGS --config=${newlib_cfg})
      list(APPEND TOOLCHAIN_C_FLAGS --config=${newlib_cfg})
    endif()
  endif()

  if(CONFIG_PICOLIBC)
    file(GLOB_RECURSE picolibc_cfg ${LLVM_TOOLCHAIN_PATH}/picolibc.cfg)
    if(picolibc_cfg)
      list(GET picolibc_cfg 0 picolibc_cfg)
      set_linker_property(PROPERTY c_library "--config=${picolibc_cfg};-lc")
      list(APPEND CMAKE_REQUIRED_FLAGS --config=${picolibc_cfg})
      list(APPEND TOOLCHAIN_C_FLAGS --config=${picolibc_cfg})
    endif()
  endif()

  # Compiler capability probes run through try_compile(), which only sees
  # CMAKE_REQUIRED_FLAGS. The target flags gathered in TOOLCHAIN_C_FLAGS are
  # applied as target properties and never reach it. CMake does propagate
  # '--target=<triple>', but the triples used by the LLVM toolchain only pin the
  # architecture profile, so the CPU, FPU and ABI have to be passed explicitly
  # for probe results to describe the target actually being built.
  if("${ARCH}" STREQUAL "arm")
    list(APPEND CMAKE_REQUIRED_FLAGS ${ARM_C_FLAGS})
  elseif("${ARCH}" STREQUAL "arm64")
    if(DEFINED GCC_M_CPU)
      list(APPEND CMAKE_REQUIRED_FLAGS -mcpu=${GCC_M_CPU})
    endif()
    if(DEFINED GCC_M_ARCH)
      list(APPEND CMAKE_REQUIRED_FLAGS -march=${GCC_M_ARCH})
    endif()
  elseif("${ARCH}" STREQUAL "riscv")
    list(APPEND CMAKE_REQUIRED_FLAGS ${RISCV_C_FLAGS})
  endif()

  list(APPEND CMAKE_REQUIRED_FLAGS -nostartfiles -nostdlib ${isystem_include_flags})
  string(REPLACE ";" " " CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS}")

endif()

# arch/posix/x86_64.cmake adds -m32 in its own directory scope, which llext
# targets do not see. Pass it to llext too so the compiler and linker match.
# CMAKE_HOST_SYSTEM_PROCESSOR is not set yet at this point.
if(CONFIG_ARCH_POSIX AND NOT CONFIG_64BIT)
  if(NATIVE_TARGET_HOST)
    set(llext_target_host ${NATIVE_TARGET_HOST})
  else()
    cmake_host_system_information(RESULT llext_target_host QUERY OS_PLATFORM)
  endif()
  if("${llext_target_host}" MATCHES ".*86.*")
    list(APPEND LLEXT_APPEND_FLAGS -m32)
  endif()
  unset(llext_target_host)
endif()

# Override the default implementation in target_template.cmake.
function(compiler_set_linker_properties)

  compiler_simple_options(simple_options)

  if(NOT CONFIG_CPP_EXCEPTIONS)
    get_property(no_exceptions TARGET compiler-cpp PROPERTY no_exceptions)
    list(APPEND simple_options ${no_exceptions})
  endif()

  if(NOT CONFIG_CPP_RTTI)
    get_property(no_rtti TARGET compiler-cpp PROPERTY no_rtti)
    list(APPEND simple_options ${no_rtti})
  endif()

  if(DEFINED CMAKE_C_COMPILER_TARGET)
    set(target_flag "--target=${CMAKE_C_COMPILER_TARGET}")
  endif()

  execute_process(
    COMMAND ${CMAKE_C_COMPILER} ${TOOLCHAIN_C_FLAGS} ${COMPILER_OPTIMIZATION_FLAG} ${simple_options}
    ${target_flag}
    --print-libgcc-file-name
    OUTPUT_VARIABLE library_path
    OUTPUT_STRIP_TRAILING_WHITESPACE
    )

  get_filename_component(library_dir ${library_path} DIRECTORY)
  set_linker_property(PROPERTY lib_include_dir "-L\"${library_dir}\"")

  get_filename_component(library_basename ${library_path} NAME_WLE)
  string(REPLACE lib "" library_name ${library_basename})

  set_linker_property(PROPERTY rt_library "-l${library_name}")
endfunction()
