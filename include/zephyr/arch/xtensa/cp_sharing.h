/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Coprocessors whose registers are preserved across context switches
 *
 * Describes the coprocessors selected by the @kconfig{CONFIG_XTENSA_CP1_SHARING}
 * to @kconfig{CONFIG_XTENSA_CP7_SHARING} options, and includes the save area
 * definitions and macros of the core configuration. Coprocessor 0, the
 * floating-point unit where present, is left to @kconfig{CONFIG_FPU_SHARING}.
 */

#ifndef ZEPHYR_INCLUDE_ARCH_XTENSA_CP_SHARING_H_
#define ZEPHYR_INCLUDE_ARCH_XTENSA_CP_SHARING_H_

#ifdef CONFIG_XTENSA_CP_SHARING

#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>
#include <xtensa/config/tie.h>

#if defined(CONFIG_XTENSA_EAGER_CP_SHARING) && defined(CONFIG_XTENSA_LAZY_CP_SHARING)
#error "Coprocessors are shared either eagerly or lazily, not both"
#endif

/** Coprocessors whose registers are preserved, as a mask of CPENABLE bits */
#define XTENSA_CP_MASK                                                                             \
	((IS_ENABLED(CONFIG_XTENSA_CP1_SHARING) << 1) |                                            \
	 (IS_ENABLED(CONFIG_XTENSA_CP2_SHARING) << 2) |                                            \
	 (IS_ENABLED(CONFIG_XTENSA_CP3_SHARING) << 3) |                                            \
	 (IS_ENABLED(CONFIG_XTENSA_CP4_SHARING) << 4) |                                            \
	 (IS_ENABLED(CONFIG_XTENSA_CP5_SHARING) << 5) |                                            \
	 (IS_ENABLED(CONFIG_XTENSA_CP6_SHARING) << 6) |                                            \
	 (IS_ENABLED(CONFIG_XTENSA_CP7_SHARING) << 7))

#ifndef _ASMLANGUAGE
/** Highest coprocessor number in XTENSA_CP_MASK, which sizes the per-CPU owner arrays */
#if defined(CONFIG_XTENSA_CP7_SHARING)
#define XTENSA_CP_MAX 7
#elif defined(CONFIG_XTENSA_CP6_SHARING)
#define XTENSA_CP_MAX 6
#elif defined(CONFIG_XTENSA_CP5_SHARING)
#define XTENSA_CP_MAX 5
#elif defined(CONFIG_XTENSA_CP4_SHARING)
#define XTENSA_CP_MAX 4
#elif defined(CONFIG_XTENSA_CP3_SHARING)
#define XTENSA_CP_MAX 3
#elif defined(CONFIG_XTENSA_CP2_SHARING)
#define XTENSA_CP_MAX 2
#else
#define XTENSA_CP_MAX 1
#endif
#endif /* !_ASMLANGUAGE */

#ifdef _ASMLANGUAGE
/* Save area helper macros used by the ones of tie-asm.h */
#include <xtensa/coreasm.h>
#include <xtensa/config/tie-asm.h>
#endif /* _ASMLANGUAGE */

#endif /* CONFIG_XTENSA_CP_SHARING */

#endif /* ZEPHYR_INCLUDE_ARCH_XTENSA_CP_SHARING_H_ */
