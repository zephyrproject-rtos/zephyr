# First step is to inherit all properties from gcc, as clang is compatible with most flags.
include(${ZEPHYR_BASE}/cmake/compiler/gcc/compiler_flags.cmake)

# Now, let's overwrite the flags that are different in clang.

set_property(TARGET compiler-cpp PROPERTY dialect_cpp2a "-std=c++2a"
  "-Wno-register" "-Wno-deprecated-volatile")
set_property(TARGET compiler-cpp PROPERTY dialect_cpp20 "-std=c++20"
  "-Wno-register" "-Wno-deprecated-volatile")
set_property(TARGET compiler-cpp PROPERTY dialect_cpp2b "-std=c++2b"
  "-Wno-register" "-Wno-deprecated-volatile")
set_property(TARGET compiler-cpp PROPERTY dialect_cpp23 "-std=c++23"
  "-Wno-register" "-Wno-deprecated-volatile")
set_property(TARGET compiler-cpp PROPERTY dialect_cpp26 "-std=c++26"
  "-Wno-register" "-Wno-deprecated-volatile")

########################################################
# Setting compiler properties for gcc / g++ compilers. #
########################################################

#####################################################
# This section covers flags related to optimization #
#####################################################

set_compiler_property(PROPERTY optimization_fast -O3 -ffast-math)

# Clang uses -flto=thin (parallel) and -flto=full (single-threaded) instead
# of the GCC-specific -flto=auto and -flto=1 forms.
set_compiler_property(PROPERTY optimization_lto -flto=thin)
set_compiler_property(PROPERTY optimization_lto_st -flto=full)

#######################################################
# This section covers flags related to warning levels #
#######################################################

# clang option standard warning base in Zephyr
check_set_compiler_property(PROPERTY warning_base
                            -Wall
                            -Wformat
                            -Wformat-security
                            -Wno-format-zero-length
                            -Wno-unused-but-set-variable
                            -Wno-typedef-redefinition
                            -Wno-deprecated-non-prototype
                            -Wno-parentheses-equality
)

# C implicit promotion rules will want to make floats into doubles very easily
check_set_compiler_property(APPEND PROPERTY warning_base -Wdouble-promotion)

check_set_compiler_property(APPEND PROPERTY warning_base -Wno-pointer-sign)

# Prohibit void pointer arithmetic. Illegal in C99
check_set_compiler_property(APPEND PROPERTY warning_base -Wpointer-arith)

# clang options for warning levels 1, 2, 3, when using `-DW=[1|2|3]`
set_compiler_property(PROPERTY warning_dw_1
                      -Wextra
                      -Wunused
                      -Wno-unused-parameter
                      -Wmissing-declarations
                      -Wmissing-format-attribute
)
check_set_compiler_property(APPEND PROPERTY warning_dw_1
                            -Wold-style-definition
                            -Wmissing-prototypes
                            -Wmissing-include-dirs
                            -Wunused-but-set-variable
                            -Wno-missing-field-initializers
)

set_compiler_property(PROPERTY warning_dw_2
                      -Waggregate-return
                      -Wcast-align
                      -Wdisabled-optimization
                      -Wnested-externs
                      -Wshadow
)

check_set_compiler_property(APPEND PROPERTY warning_dw_2
                            -Wlogical-op
                            -Wmissing-field-initializers
)

set_compiler_property(PROPERTY warning_dw_3
                      -Wbad-function-cast
                      -Wcast-qual
                      -Wconversion
                      -Wpacked
                      -Wpadded
                      -Wpointer-arith
                      -Wredundant-decls
                      -Wswitch-default
)

check_set_compiler_property(APPEND PROPERTY warning_dw_3
                            -Wpacked-bitfield-compat
                            -Wvla
)


check_set_compiler_property(PROPERTY warning_extended
                            #FIXME: need to fix all of those
                            -Wno-self-assign
                            -Wno-initializer-overrides
                            -Wno-section
                            -Wno-gnu
)

set_compiler_property(PROPERTY warning_error_coding_guideline
                      -Werror=vla
                      -Wimplicit-fallthrough
                      -Wconversion
                      -Woverride-init
)

###########################################################################
# This section covers flags related to C or C++ standards / standard libs #
###########################################################################

# No printf-return-value optimizations in clang
set_compiler_property(PROPERTY no_printf_return_value)

# Clang does not support "-Wno-volatile"
set_property(TARGET compiler-cpp PROPERTY dialect_cpp2a "-std=c++2a" "-Wno-register")
set_property(TARGET compiler-cpp PROPERTY dialect_cpp20 "-std=c++20" "-Wno-register")
set_property(TARGET compiler-cpp PROPERTY dialect_cpp2b "-std=c++2b" "-Wno-register")

###################################################
# This section covers all remaining C / C++ flags #
###################################################

# clang flags for coverage generation
if(CONFIG_COVERAGE_NATIVE_SOURCE)
  set_compiler_property(PROPERTY coverage -fprofile-instr-generate -fcoverage-mapping)
elseif(CONFIG_RISCV)
  # Clang puts counters of up to 8 bytes in an unnamed .sbss section, which
  # the linker script cannot place in the gcov bss section.
  set_compiler_property(PROPERTY coverage --coverage -fno-inline -msmall-data-limit=0)
else()
  set_compiler_property(PROPERTY coverage --coverage -fno-inline)
endif()

# clang flags for heap KASAN instrumentation.
set_compiler_property(PROPERTY heap_kasan
  -fsanitize=kernel-address
  -mllvm;-asan-instrumentation-with-call-threshold=0
  -mllvm;-asan-globals=0
  -mllvm;-asan-stack=0
  -mllvm;-asan-instrument-reads=0)

# Flag to disable heap KASAN instrumentation on a specific source file.
set_compiler_property(PROPERTY no_heap_kasan -fno-sanitize=kernel-address)

# No property flag, clang doesn't understand fortify at all
set_compiler_property(PROPERTY security_fortify_compile_time)
set_compiler_property(PROPERTY security_fortify_run_time)

# No property flag, this is used by the POSIX arch based targets when building with the host libC,
# But clang has problems compiling these with -fno-freestanding.
check_set_compiler_property(PROPERTY hosted)

# clang flag to save temporary object files
set_compiler_property(PROPERTY save_temps -save-temps)

# clang doesn't handle the -T flag
set_compiler_property(PROPERTY linker_script -Wl,-T)

# clang flag for colourful diagnostic messages
set_compiler_property(PROPERTY diagnostic -fcolor-diagnostics)

# clang flag to disable macro backtrace in diagnostics (can't fully disable it, so limit to 1)
set_compiler_property(PROPERTY no_track_macro_expansion "-fmacro-backtrace-limit=1")

if(CONFIG_RISCV)
  set_compiler_property(PROPERTY no_global_merge "")
else()
  set_compiler_property(PROPERTY no_global_merge "-mno-global-merge")
endif()

set_compiler_property(PROPERTY specs)

# Clang doesn't support -mstack-protector-guard flags. Override the properties
# inherited from GCC to only include the base -fstack-protector variants.
set_compiler_property(PROPERTY security_canaries -fstack-protector)
set_compiler_property(PROPERTY security_canaries_strong -fstack-protector-strong)
set_compiler_property(PROPERTY security_canaries_all -fstack-protector-all)
set_compiler_property(PROPERTY security_canaries_explicit -fstack-protector-explicit)
set_compiler_property(PROPERTY security_canaries_global)

# Clang supports -finstrument-functions (inherited from gcc/compiler_flags.cmake)
# but not the GCC-only exclude-function/file-list options. Clear those so they
# are not passed to the compiler; exclude hot paths with __no_instrumentation__
# instead (see CONFIG_INSTRUMENTATION_EXCLUDE_* Kconfig help).
set_compiler_property(PROPERTY func_instrumentation_exclude_function_list)
set_compiler_property(PROPERTY func_instrumentation_exclude_file_list)
