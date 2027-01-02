/*
 * Copyright (c) 2021 BayLibre, SAS
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/interrupt_controller/gicv3_its.h>
#include <zephyr/drivers/pcie/msi.h>
#include <zephyr/logging/log.h>

#include "pcie_its_msi.h"

LOG_MODULE_REGISTER(pcie_its_msi, CONFIG_PCIE_LOG_LEVEL);

static uint8_t pcie_its_msi_vector_count(bool msix, uint8_t n_vector)
{
	uint8_t count = 1U;

	if (msix) {
		return n_vector;
	}

	/*
	 * Ordinary MSI encodes the message count as a power of two, so report
	 * only the vectors the endpoint can actually signal.
	 */
	while ((uint16_t)(count << 1U) <= n_vector) {
		count <<= 1U;
	}

	return count;
}

uint8_t pcie_its_msi_device_setup(const struct device *its, unsigned int priority,
				  msi_vector_t *vectors, uint8_t n_vector)
{
	unsigned int device_id;
	unsigned int first_intid;
	uint64_t msi_addr;
	bool msix = false;
	pcie_bdf_t bdf;
	int ret = 0;

	if ((vectors == NULL) || (n_vector == 0U)) {
		return 0U;
	}

#ifdef CONFIG_PCIE_MSI_X
	msix = vectors[0].msix;
#endif

	bdf = vectors[0].bdf;

	/*
	 * Vectors for multiple BDFs are not supported: each BDF needs its own
	 * ITS DeviceID table, which cannot be sized correctly here because more
	 * vectors may be allocated later.
	 */
	for (size_t i = 1U; i < n_vector; i++) {
		if (vectors[i].bdf != bdf) {
			LOG_ERR("multiple BDFs in a single MSI vector allocation");
			return 0U;
		}
	}

	if (!device_is_ready(its)) {
		LOG_ERR_DEVICE_NOT_READY(its);
		return 0U;
	}

	n_vector = pcie_its_msi_vector_count(msix, n_vector);
	device_id = PCI_BDF_TO_DEVID(bdf);

	while (n_vector > 0U) {
		ret = its_setup_deviceid(its, device_id, n_vector);
		if (ret == 0) {
			ret = its_alloc_map_intids(its, device_id, n_vector, &first_intid);
			if (ret == 0) {
				break;
			}

			LOG_WRN("failed to allocate %u %s vectors for DeviceID %#x (%d)",
				(unsigned int)n_vector, msix ? "MSI-X" : "MSI", device_id, ret);

			if (ret != -ENOSPC) {
				return 0U;
			}
		} else if ((ret != -ENOMEM) && (ret != -ENOTSUP)) {
			LOG_ERR("failed to set up %s for DeviceID %#x (%d)", msix ? "MSI-X" : "MSI",
				device_id, ret);
			return 0U;
		}

		/* Ordinary MSI requires a power-of-two vector count. */
		n_vector = msix ? (n_vector - 1U) : (n_vector >> 1U);
	}

	if (n_vector == 0U) {
		LOG_ERR("failed to allocate %s vectors for DeviceID %#x (%d)",
			msix ? "MSI-X" : "MSI", device_id, ret);
		return 0U;
	}

	msi_addr = its_get_msi_addr(its);
	for (size_t i = 0U; i < n_vector; i++) {
		vectors[i].arch.irq = first_intid + (unsigned int)i;
		vectors[i].arch.address = msi_addr;
		vectors[i].arch.eventid = (unsigned int)i;
		vectors[i].arch.priority = priority;
	}

	return n_vector;
}
