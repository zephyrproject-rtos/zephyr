/*
 * Copyright (c) 2025 NXP Semicondutors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ARCH_X86_INTEL64_CFI_H_
#define ZEPHYR_INCLUDE_ARCH_X86_INTEL64_CFI_H_

/* Mark the return address as undefined: unwinding stops at this frame */
#define ARCH_CFI_UNDEFINED_RETURN_ADDRESS() __asm__ volatile(".cfi_undefined rip")

#endif /* ZEPHYR_INCLUDE_ARCH_X86_INTEL64_CFI_H_ */
