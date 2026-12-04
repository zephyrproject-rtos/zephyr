# SPDX-License-Identifier: Apache-2.0

# Configures CMake for using GCC

find_program(CMAKE_C_COMPILER gcc)

if(CONFIG_CPP)
  set(cplusplus_compiler g++)
else()
  if(EXISTS g++)
    set(cplusplus_compiler g++)
  else()
    # When the toolchain doesn't support C++, and we aren't building
    # with C++ support just set it to something so CMake doesn't
    # crash, it won't actually be called
    set(cplusplus_compiler ${CMAKE_C_COMPILER})
  endif()
endif()
find_program(CMAKE_CXX_COMPILER ${cplusplus_compiler}     CACHE INTERNAL " " FORCE)
find_program(CMAKE_GCOV gcov)

set(NOSTDINC "")

# Note that NOSYSDEF_CFLAG may be an empty string, and
# set_ifndef() does not work with empty string.
if(NOT DEFINED NOSYSDEF_CFLAG)
  set(NOSYSDEF_CFLAG -undef)
endif()

foreach(file_name include/stddef.h)
  execute_process(
    COMMAND ${CMAKE_C_COMPILER} --print-file-name=${file_name}
    OUTPUT_VARIABLE _OUTPUT
    )
  get_filename_component(_OUTPUT "${_OUTPUT}" DIRECTORY)
  string(REGEX REPLACE "\n" "" _OUTPUT "${_OUTPUT}")

  list(APPEND NOSTDINC ${_OUTPUT})
endforeach()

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

list(APPEND LLEXT_EDK_REMOVE_FLAGS
    --sysroot=.*
    -fmacro-prefix-map=.*
    )

list(APPEND LLEXT_EDK_APPEND_FLAGS
    -nodefaultlibs
    )
