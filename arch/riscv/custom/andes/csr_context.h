/*
 * Copyright (c) 2025 Andes Technology Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Extra definitions required for CONFIG_RISCV_SOC_CONTEXT_SAVE.
 */

#ifndef ZEPHYR_ARCH_RISCV_CUSTOM_ANDES_CSR_CONTEXT_H_
#define ZEPHYR_ARCH_RISCV_CUSTOM_ANDES_CSR_CONTEXT_H_

#ifdef CONFIG_RISCV_SOC_CONTEXT_SAVE

/* Andes V5 specific registers. */
#if (defined(CONFIG_RISCV_CUSTOM_CSR_ANDES_PFT) || \
	(defined(CONFIG_CPU_ANDES_N22) && defined(CONFIG_RISCV_HAS_CLIC))) && \
	defined(CONFIG_RISCV_CUSTOM_CSR_ANDES_HWDSP)
	#define CUSTOM_CSR_ESF_MEMBERS			\
		unsigned long mxstatus;			\
		unsigned long ucode			\

	#define CUSTOM_CSR_ESF_INIT			\
		0,					\
		0

#elif defined(CONFIG_RISCV_CUSTOM_CSR_ANDES_PFT) || \
	(defined(CONFIG_CPU_ANDES_N22) && defined(CONFIG_RISCV_HAS_CLIC))
	#define CUSTOM_CSR_ESF_MEMBERS			\
		unsigned long mxstatus

	#define CUSTOM_CSR_ESF_INIT			\
		0

#elif defined(CONFIG_RISCV_CUSTOM_CSR_ANDES_HWDSP)
	#define CUSTOM_CSR_ESF_MEMBERS			\
		unsigned long ucode

	#define CUSTOM_CSR_ESF_INIT			\
		0

#else
	/* Avoid an empty struct */
	#define CUSTOM_CSR_ESF_MEMBERS			\
		unsigned long reserved

	#define CUSTOM_CSR_ESF_INIT			\
		0

#endif

#endif /* CONFIG_RISCV_SOC_CONTEXT_SAVE */

#endif /* ZEPHYR_ARCH_RISCV_CUSTOM_ANDES_CSR_CONTEXT_H_ */
