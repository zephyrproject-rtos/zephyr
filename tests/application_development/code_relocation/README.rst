.. _code_relocation:

Code relocation
#################

Overview
********
A simple example that demonstrates the relocation of code, data, bss and noinit
sections. They go to an ``SRAM2`` region from a custom linker script, or to
``RAM`` and ``EXTMEM`` on SoCs whose own linker script places them.

The build also checks that relocation directives do not appear as source files in
the CMake File API codemodel and that generator expressions forwarded through
multiple target properties resolve to the expected file list.
