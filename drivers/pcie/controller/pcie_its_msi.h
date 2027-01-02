/*
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_PCIE_CONTROLLER_PCIE_ITS_MSI_H_
#define ZEPHYR_DRIVERS_PCIE_CONTROLLER_PCIE_ITS_MSI_H_

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/pcie/msi.h>

#ifdef CONFIG_GIC_V3_ITS
uint8_t pcie_its_msi_device_setup(const struct device *its, unsigned int priority,
				  msi_vector_t *vectors, uint8_t n_vector);
#else
static inline uint8_t pcie_its_msi_device_setup(const struct device *its, unsigned int priority,
						msi_vector_t *vectors, uint8_t n_vector)
{
	ARG_UNUSED(its);
	ARG_UNUSED(priority);
	ARG_UNUSED(vectors);
	ARG_UNUSED(n_vector);

	return 0U;
}
#endif

#endif /* ZEPHYR_DRIVERS_PCIE_CONTROLLER_PCIE_ITS_MSI_H_ */
