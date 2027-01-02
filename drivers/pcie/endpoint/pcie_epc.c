/*
 * SPDX-FileCopyrightText: Copyright 2020 The Apache Software Foundation
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Ported and modified for Zephyr from Apache NuttX 13.1.0
 * (2b5c0de5e933281c209f954a63b99cf10c132346).
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/drivers/pci/pci_epc.c
 *
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.  The
 * ASF licenses this file to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance with the
 * License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 * Apache NuttX
 * Copyright 2020 The Apache Software Foundation
 *
 * This product includes software developed at
 * The Apache Software Foundation (http://www.apache.org/).
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epc.h>
#include <zephyr/drivers/pcie/msi.h>

#include "pcie_epc_mem.h"

LOG_MODULE_REGISTER(pcie_epc, CONFIG_PCIE_EP_LOG_LEVEL);

static inline bool pcie_epc_funcno_valid(const struct device *dev, uint8_t funcno)
{
	const struct pcie_epc_config *cfg = dev->config;

	return funcno < cfg->max_functions;
}

static inline bool pcie_epc_interrupts_valid(uint16_t interrupts, uint16_t max_vectors)
{
	return interrupts >= 1U && interrupts <= max_vectors;
}

static inline bool pcie_epc_barno_valid(int barno)
{
	return barno >= 0 && barno < PCIE_CONF_BAR_COUNT;
}

static inline bool pcie_epc_bar_valid(const struct pcie_epf_bar *bar)
{
	return bar != NULL && pcie_epc_barno_valid(bar->barno) &&
	       (!PCIE_CONF_BAR_64(bar->flags) || bar->barno < PCIE_CONF_BAR_COUNT - 1U);
}

static inline bool pcie_epc_bar_size_valid(const struct pcie_epf_bar *bar)
{
	return IS_POWER_OF_TWO(bar->size) &&
	       (bar->size <= UINT32_MAX || PCIE_CONF_BAR_64(bar->flags));
}

static inline const struct pcie_epc_driver_api *pcie_epc_api(const struct device *dev)
{
	return DEVICE_API_GET(pcie_epc, dev);
}

int pcie_epc_get_next_free_bar(const struct pcie_epc_features *epc_features, int barno)
{
	unsigned long free_bar;

	if (epc_features == NULL || barno < 0) {
		return -EINVAL;
	}

	if (barno >= PCIE_CONF_BAR_COUNT) {
		return -ENOENT;
	}

	/* If 'bar - 1' is a 64-bit BAR, move to the next BAR */
	if (((epc_features->bar_fixed_64bit << 1) & BIT(barno)) != 0U) {
		barno++;
	}

	/* Find if the reserved BAR is also a 64-bit BAR */
	free_bar = epc_features->bar_reserved & epc_features->bar_fixed_64bit;

	/* Set the adjacent bit if the reserved BAR is also a 64-bit BAR */
	free_bar <<= 1;
	free_bar |= epc_features->bar_reserved;

	while (barno < PCIE_CONF_BAR_COUNT && (free_bar & BIT(barno)) != 0U) {
		barno++;
	}

	if (barno >= PCIE_CONF_BAR_COUNT) {
		return -ENOENT;
	}

	return barno;
}

const struct pcie_epc_features *pcie_epc_get_features(const struct device *dev, uint8_t funcno)
{
	const struct pcie_epc_features *epc_features;
	struct pcie_epc_ctrl *epc;

	if (dev == NULL || !pcie_epc_funcno_valid(dev, funcno)) {
		return NULL;
	}

	if (pcie_epc_api(dev)->get_features == NULL) {
		return NULL;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	epc_features = pcie_epc_api(dev)->get_features(dev, funcno);
	k_mutex_unlock(&epc->lock);

	return epc_features;
}

int pcie_epc_stop(const struct device *dev)
{
	struct pcie_epc_ctrl *epc;
	int ret;

	if (dev == NULL) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->stop == NULL) {
		return -ENOTSUP;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	ret = pcie_epc_api(dev)->stop(dev);
	if (ret == 0) {
		epc->started = false;
	}
	k_mutex_unlock(&epc->lock);

	return ret;
}

int pcie_epc_start(const struct device *dev)
{
	struct pcie_epc_ctrl *epc;
	int ret;

	if (dev == NULL) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->start == NULL) {
		return -ENOTSUP;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	if (epc->started) {
		k_mutex_unlock(&epc->lock);
		return -EALREADY;
	}

	ret = pcie_epc_api(dev)->start(dev);
	if (ret >= 0) {
		epc->started = true;
	}

	k_mutex_unlock(&epc->lock);
	return ret;
}

int pcie_epc_raise_irq(const struct device *dev, uint8_t funcno, enum pcie_epc_irq_type type,
		       uint16_t interrupt_num)
{
	struct pcie_epc_ctrl *epc;
	int ret;

	if (dev == NULL || !pcie_epc_funcno_valid(dev, funcno)) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->raise_irq == NULL) {
		return -ENOTSUP;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	ret = pcie_epc_api(dev)->raise_irq(dev, funcno, type, interrupt_num);
	k_mutex_unlock(&epc->lock);
	return ret;
}

int pcie_epc_map_msi_irq(const struct device *dev, uint8_t funcno, uintptr_t phys_addr,
			 uint16_t interrupt_num, uint32_t entry_size, uint32_t *msi_data,
			 uint32_t *msi_addr_offset)
{
	struct pcie_epc_ctrl *epc;
	int ret;

	if (dev == NULL || interrupt_num == 0U || entry_size == 0U || msi_data == NULL ||
	    msi_addr_offset == NULL || !pcie_epc_funcno_valid(dev, funcno)) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->map_msi_irq == NULL) {
		return -ENOTSUP;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	ret = pcie_epc_api(dev)->map_msi_irq(dev, funcno, phys_addr, interrupt_num, entry_size,
					     msi_data, msi_addr_offset);
	k_mutex_unlock(&epc->lock);
	return ret;
}

int pcie_epc_get_msi(const struct device *dev, uint8_t funcno)
{
	struct pcie_epc_ctrl *epc;
	int interrupt;

	if (dev == NULL || !pcie_epc_funcno_valid(dev, funcno)) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->get_msi == NULL) {
		return -ENOTSUP;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	interrupt = pcie_epc_api(dev)->get_msi(dev, funcno);
	k_mutex_unlock(&epc->lock);

	if (interrupt > PCIE_MSI_MAX_EXPONENT) {
		return -EIO;
	}

	if (interrupt >= 0) {
		interrupt = 1U << interrupt;
	}

	return interrupt;
}

int pcie_epc_set_msi(const struct device *dev, uint8_t funcno, uint8_t interrupts)
{
	struct pcie_epc_ctrl *epc;
	int ret;

	if (dev == NULL || !pcie_epc_funcno_valid(dev, funcno) ||
	    !pcie_epc_interrupts_valid(interrupts, PCIE_MSI_MAX_VECTORS)) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->set_msi == NULL) {
		return -ENOTSUP;
	}

	epc = dev->data;

	/* Encode the number of vectors as log2, as used by the Multiple
	 * Message Capable field of the MSI Message Control register.
	 */
	interrupts = (uint8_t)find_msb_set(interrupts - 1U);

	k_mutex_lock(&epc->lock, K_FOREVER);
	ret = pcie_epc_api(dev)->set_msi(dev, funcno, interrupts);
	k_mutex_unlock(&epc->lock);
	return ret;
}

int pcie_epc_get_msix(const struct device *dev, uint8_t funcno)
{
	struct pcie_epc_ctrl *epc;
	int interrupt;

	if (dev == NULL || !pcie_epc_funcno_valid(dev, funcno)) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->get_msix == NULL) {
		return -ENOTSUP;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	interrupt = pcie_epc_api(dev)->get_msix(dev, funcno);
	k_mutex_unlock(&epc->lock);

	if (interrupt < 0) {
		return interrupt;
	}

	if ((uint32_t)interrupt >= PCIE_MSIX_MAX_VECTORS) {
		return -EIO;
	}

	return interrupt + 1;
}

int pcie_epc_set_msix(const struct device *dev, uint8_t funcno, uint16_t interrupts, int barno,
		      uint32_t offset)
{
	struct pcie_epc_ctrl *epc;
	int ret;

	if (dev == NULL || !pcie_epc_funcno_valid(dev, funcno) || !pcie_epc_barno_valid(barno) ||
	    !pcie_epc_interrupts_valid(interrupts, PCIE_MSIX_MAX_VECTORS) ||
	    !IS_ALIGNED(offset, PCIE_MSIX_TABLE_ALIGN)) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->set_msix == NULL) {
		return -ENOTSUP;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	ret = pcie_epc_api(dev)->set_msix(dev, funcno, interrupts - 1U, barno, offset);
	k_mutex_unlock(&epc->lock);

	return ret;
}

void pcie_epc_unmap_addr(const struct device *dev, uint8_t funcno, uintptr_t phys_addr)
{
	struct pcie_epc_ctrl *epc;

	if (dev == NULL) {
		return;
	}

	if (!pcie_epc_funcno_valid(dev, funcno) || pcie_epc_api(dev)->unmap_addr == NULL) {
		return;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	pcie_epc_api(dev)->unmap_addr(dev, funcno, phys_addr);
	k_mutex_unlock(&epc->lock);
}

int pcie_epc_map_addr(const struct device *dev, uint8_t funcno, uintptr_t phys_addr,
		      uint64_t pci_addr, size_t size)
{
	struct pcie_epc_ctrl *epc;
	int ret;

	/* A mapping needs a controller and at least one byte. */
	if (dev == NULL || size == 0U || !pcie_epc_funcno_valid(dev, funcno)) {
		return -EINVAL;
	}

	/* The last byte must have a representable PCI address. */
	if (size - 1U > UINT64_MAX - pci_addr) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->map_addr == NULL) {
		return -ENOTSUP;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	/* The entire local range must fit in a single outbound window. */
	if (!pcie_epc_mem_contains(dev, phys_addr, size)) {
		ret = -EINVAL;
	} else {
		ret = pcie_epc_api(dev)->map_addr(dev, funcno, phys_addr, pci_addr, size);
	}

	k_mutex_unlock(&epc->lock);

	return ret;
}

int pcie_epc_dma_xfer(const struct device *dev, uintptr_t mapped_addr, uintptr_t local_addr,
		      uint32_t size, bool fromdev)
{
	if (dev == NULL || size == 0U) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->dma_xfer == NULL) {
		return -ENOTSUP;
	}

	/* Not under the EPC lock: a transfer can be long, the driver serializes its DMA */
	return pcie_epc_api(dev)->dma_xfer(dev, mapped_addr, local_addr, size, fromdev);
}

void pcie_epc_clear_bar(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar)
{
	struct pcie_epc_ctrl *epc;

	if (dev == NULL || !pcie_epc_bar_valid(bar) || !pcie_epc_funcno_valid(dev, funcno)) {
		return;
	}

	if (pcie_epc_api(dev)->clear_bar == NULL) {
		return;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	pcie_epc_api(dev)->clear_bar(dev, funcno, bar);
	k_mutex_unlock(&epc->lock);
}

int pcie_epc_set_bar(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar)
{
	struct pcie_epc_ctrl *epc;
	int ret;

	if (dev == NULL || !pcie_epc_bar_valid(bar) || !pcie_epc_bar_size_valid(bar) ||
	    !pcie_epc_funcno_valid(dev, funcno)) {
		return -EINVAL;
	}

	if (pcie_epc_api(dev)->set_bar == NULL) {
		return -ENOTSUP;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	ret = pcie_epc_api(dev)->set_bar(dev, funcno, bar);
	k_mutex_unlock(&epc->lock);

	return ret;
}

int pcie_epc_write_header(const struct device *dev, uint8_t funcno, struct pcie_epf_header *header)
{
	struct pcie_epc_ctrl *epc;
	int ret;

	if (dev == NULL || header == NULL || !pcie_epc_funcno_valid(dev, funcno)) {
		return -EINVAL;
	}

	/* The configuration header is fixed in the hardware */
	if (pcie_epc_api(dev)->write_header == NULL) {
		return 0;
	}

	epc = dev->data;

	k_mutex_lock(&epc->lock, K_FOREVER);
	ret = pcie_epc_api(dev)->write_header(dev, funcno, header);
	k_mutex_unlock(&epc->lock);
	return ret;
}

int pcie_epc_add_epfdev(const struct device *dev, struct pcie_epf_device *epf)
{
	struct pcie_epc_ctrl *epc;
	uint8_t funcno;
	k_spinlock_key_t key;
	int ret;

	if (dev == NULL || epf == NULL || epf->ops == NULL || epf->ops->bind == NULL) {
		return -EINVAL;
	}

	if (epf->epc != NULL) {
		return -EBUSY;
	}

	epc = dev->data;
	k_mutex_lock(&epc->lock, K_FOREVER);

	/* The functions cannot change once the host can enumerate them */
	if (epc->started) {
		ret = -EBUSY;
		goto out;
	}

	for (funcno = 0; pcie_epc_funcno_valid(dev, funcno); funcno++) {
		if ((epc->funcno_map & BIT(funcno)) == 0U) {
			break;
		}
	}

	if (!pcie_epc_funcno_valid(dev, funcno)) {
		LOG_ERR("Exceeding max supported Function Number");
		ret = -ENOENT;
		goto out;
	}

	epc->funcno_map |= BIT(funcno);
	epf->funcno = funcno;
	epf->epc = dev;

	/* Notify the function that it has been bound to the EPC device */
	ret = epf->ops->bind(epf);
	epf->is_bound = (ret >= 0);

	if (ret < 0) {
		epc->funcno_map &= ~BIT(funcno);
		epf->epc = NULL;
	} else {
		key = k_spin_lock(&epc->epf_lock);
		sys_dlist_append(&epc->epf, &epf->epc_node);
		/* Initialization may have completed before or during bind(). */
		if (epc->core_initialized && epf->event_ops != NULL &&
		    epf->event_ops->core_init != NULL) {
			epf->event_ops->core_init(epf);
		}
		k_spin_unlock(&epc->epf_lock, key);
		ret = 0;
	}

out:
	k_mutex_unlock(&epc->lock);

	return ret;
}

int pcie_epc_remove_epfdev(const struct device *dev, struct pcie_epf_device *epf)
{
	struct pcie_epc_ctrl *epc;
	k_spinlock_key_t key;

	if (dev == NULL || epf == NULL || epf->epc != dev) {
		return -EINVAL;
	}

	epc = dev->data;
	k_mutex_lock(&epc->lock, K_FOREVER);
	if (epc->started) {
		k_mutex_unlock(&epc->lock);
		return -EBUSY;
	}

	/* Remove the notification target before draining the function's work. */
	key = k_spin_lock(&epc->epf_lock);
	sys_dlist_remove(&epf->epc_node);
	k_spin_unlock(&epc->epf_lock, key);
	k_mutex_unlock(&epc->lock);

	/* Workers may use EPC operations while unbind waits for their exit. */
	if (epf->is_bound) {
		if (epf->ops->unbind != NULL) {
			epf->ops->unbind(epf);
		}

		epf->is_bound = false;
	}

	k_mutex_lock(&epc->lock, K_FOREVER);
	epc->funcno_map &= ~BIT(epf->funcno);
	epf->epc = NULL;
	k_mutex_unlock(&epc->lock);

	return 0;
}

enum pcie_epc_event {
	PCIE_EPC_EVENT_LINK_UP,
	PCIE_EPC_EVENT_LINK_DOWN,
	PCIE_EPC_EVENT_CORE_INIT,
	PCIE_EPC_EVENT_BME,
};

/* Deliver an event to every function, in the context of the caller */
static void pcie_epc_notify_all(const struct device *dev, enum pcie_epc_event event)
{
	struct pcie_epf_device *epf;
	struct pcie_epc_ctrl *epc;
	k_spinlock_key_t key;

	if (dev == NULL) {
		return;
	}

	epc = dev->data;

	/* Keep the targets alive until their ISR-safe callbacks return. */
	key = k_spin_lock(&epc->epf_lock);
	if (event == PCIE_EPC_EVENT_CORE_INIT) {
		epc->core_initialized = true;
	}

	SYS_DLIST_FOR_EACH_CONTAINER(&epc->epf, epf, epc_node) {
		const struct pcie_epc_event_ops *ops = epf->event_ops;
		void (*cb)(struct pcie_epf_device *epf) = NULL;

		if (ops == NULL) {
			continue;
		}

		switch (event) {
		case PCIE_EPC_EVENT_LINK_UP:
			cb = ops->link_up;
			break;
		case PCIE_EPC_EVENT_LINK_DOWN:
			cb = ops->link_down;
			break;
		case PCIE_EPC_EVENT_CORE_INIT:
			cb = ops->core_init;
			break;
		case PCIE_EPC_EVENT_BME:
			cb = ops->bme;
			break;
		default:
			break;
		}

		if (cb != NULL) {
			cb(epf);
		}
	}

	k_spin_unlock(&epc->epf_lock, key);
}

void pcie_epc_linkup(const struct device *dev)
{
	pcie_epc_notify_all(dev, PCIE_EPC_EVENT_LINK_UP);
}

void pcie_epc_linkdown(const struct device *dev)
{
	pcie_epc_notify_all(dev, PCIE_EPC_EVENT_LINK_DOWN);
}

void pcie_epc_init_notify(const struct device *dev)
{
	pcie_epc_notify_all(dev, PCIE_EPC_EVENT_CORE_INIT);
}

void pcie_epc_deinit_notify(const struct device *dev)
{
	struct pcie_epc_ctrl *epc;
	k_spinlock_key_t key;

	if (dev == NULL) {
		return;
	}

	epc = dev->data;
	key = k_spin_lock(&epc->epf_lock);
	epc->core_initialized = false;
	k_spin_unlock(&epc->epf_lock, key);
}

void pcie_epc_bme_notify(const struct device *dev)
{
	pcie_epc_notify_all(dev, PCIE_EPC_EVENT_BME);
}

int pcie_epc_init(const struct device *dev, struct k_heap *dmaheap)
{
	struct pcie_epc_ctrl *epc;

	if (dev == NULL) {
		return -EINVAL;
	}

	epc = dev->data;
	epc->dev = dev;
	epc->dmaheap = dmaheap;
	epc->core_initialized = false;
	k_mutex_init(&epc->lock);
	sys_dlist_init(&epc->epf);

	return 0;
}

void *pcie_epc_dma_alloc(const struct device *dev, size_t size)
{
	struct pcie_epc_ctrl *epc;

	if (dev == NULL) {
		return NULL;
	}

	epc = dev->data;

	if (epc->dmaheap == NULL) {
		return NULL;
	}

	return k_heap_alloc(epc->dmaheap, size, K_NO_WAIT);
}

void *pcie_epc_dma_memalign(const struct device *dev, size_t alignment, size_t size)
{
	struct pcie_epc_ctrl *epc;

	if (dev == NULL || (alignment != 0U && !IS_POWER_OF_TWO(alignment))) {
		return NULL;
	}

	epc = dev->data;

	if (epc->dmaheap == NULL) {
		return NULL;
	}

	if (alignment == 0U) {
		alignment = sizeof(void *);
	}

	return k_heap_aligned_alloc(epc->dmaheap, alignment, size, K_NO_WAIT);
}

void pcie_epc_dma_free(const struct device *dev, void *mem)
{
	struct pcie_epc_ctrl *epc;

	if (dev == NULL) {
		return;
	}

	epc = dev->data;

	if (epc->dmaheap == NULL) {
		return;
	}

	k_heap_free(epc->dmaheap, mem);
}
