#  Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
# SPDX-License-Identifier: Apache-2.0
# Debug load the elf provided to GDB and set the Renode stack pointer for ARM

load
# Load sets PC, we need to set *M*SP
set $msp = *(unsigned int *)&_vector_table
# And a clean 'thread-mode state'
set $xpsr = 0x01000000
detach
