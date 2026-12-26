/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

GTEXT(__start)
GTEXT(z_prep_c)
GDATA(z_main_stack)

/*
 * A BIO core starts at address 0, with nothing set up. Nothing interrupts it, so the kernel
 * starts on the stack that main() later runs on.
 */
SECTION_FUNC(vectors, __start)
	la sp, z_main_stack + CONFIG_MAIN_STACK_SIZE
	call z_prep_c
