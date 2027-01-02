/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_PCIE_ENDPOINT_PCIE_EPC_MEM_H_
#define ZEPHYR_DRIVERS_PCIE_ENDPOINT_PCIE_EPC_MEM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct device;

/* Check whether the entire physical range fits in one outbound window. */
bool pcie_epc_mem_contains(const struct device *dev, uintptr_t phys_addr, size_t size);

#endif /* ZEPHYR_DRIVERS_PCIE_ENDPOINT_PCIE_EPC_MEM_H_ */
