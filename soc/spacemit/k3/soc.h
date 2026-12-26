/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_SPACEMIT_K3_SOC_H_
#define ZEPHYR_SOC_SPACEMIT_K3_SOC_H_

#if defined(CONFIG_SMP) && !defined(_ASMLANGUAGE)
void spacemit_k3_aia_secondary_init(void);
#endif

#endif /* ZEPHYR_SOC_SPACEMIT_K3_SOC_H_ */
