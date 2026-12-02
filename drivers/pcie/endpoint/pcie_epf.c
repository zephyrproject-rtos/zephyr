/*
 * SPDX-License-Identifier: Apache-2.0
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
 * SPDX-FileCopyrightText: Copyright The Apache NuttX Contributors
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * Ported from NuttX 13.1.0 (2b5c0de5e933281c209f954a63b99cf10c132346).
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/drivers/pci/pci_epf.c
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epc.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epf.h>
#include <zephyr/kernel/mm.h>

LOG_MODULE_DECLARE(pcie_epc, CONFIG_PCIE_EP_LOG_LEVEL);

void pcie_epf_free_space(struct pcie_epf_device *epf, int barno, void *addr)
{
	struct pcie_epf_bar *bar;

	if (addr == NULL || barno < 0 || barno >= PCIE_CONF_BAR_COUNT) {
		return;
	}

	bar = epf->bar;

	pcie_epc_dma_free(epf->epc, addr);

	bar[barno].phys_addr = 0;
	bar[barno].addr = NULL;
	bar[barno].size = 0;
	bar[barno].barno = 0;
	bar[barno].flags = 0;
}

int pcie_epf_align_inbound_addr(struct pcie_epf_device *epf, int bar, uint64_t addr,
				uintptr_t *base, size_t *off)
{
	uint64_t align;

	if (epf == NULL || bar < 0 || bar >= PCIE_CONF_BAR_COUNT || base == NULL || off == NULL) {
		return -EINVAL;
	}

	/* Most EPC devices mask the low bits: align to the BAR size */
	align = epf->bar[bar].size;
	if (align == 0U || !IS_POWER_OF_TWO(align)) {
		return -EINVAL;
	}

	*base = (uintptr_t)ROUND_DOWN(addr, align);
	*off = (size_t)(addr & (align - 1U));

	return 0;
}

/* Like pci_epf_alloc_doorbell_embedded() of Linux, without the IOMMU mapping */
static int pcie_epf_alloc_doorbell_embedded(struct pcie_epf_device *epf, uint16_t num_db)
{
	const struct pcie_epc_aux_resource *doorbell = NULL;
	struct pcie_epc_aux_resource *res;
	struct pcie_epf_doorbell_msg *msg;
	struct pcie_epc_ctrl *epc;
	k_spinlock_key_t key;
	int count;
	int ret;

	count = pcie_epc_get_aux_resources_count(epf->epc, epf->funcno);
	if (count < 0) {
		return count;
	}

	if (count == 0) {
		return -ENODEV;
	}

	res = k_calloc(count, sizeof(*res));
	if (res == NULL) {
		return -ENOMEM;
	}

	ret = pcie_epc_get_aux_resources(epf->epc, epf->funcno, res, count);
	if (ret != 0) {
		goto out;
	}

	for (int i = 0; i < count; i++) {
		if (res[i].type == PCIE_EPC_AUX_DOORBELL_MMIO) {
			doorbell = &res[i];
			break;
		}
	}

	if (doorbell == NULL) {
		ret = -ENODEV;
		goto out;
	}

	if (!IS_ALIGNED(doorbell->phys_addr, sizeof(uint32_t))) {
		ret = -EINVAL;
		goto out;
	}

	msg = k_calloc(num_db, sizeof(*msg));
	if (msg == NULL) {
		ret = -ENOMEM;
		goto out;
	}

	/* The resource has one interrupt, every message is the same kick */
	for (uint16_t i = 0; i < num_db; i++) {
		msg[i] = (struct pcie_epf_doorbell_msg){
			.address = doorbell->phys_addr,
			.data = doorbell->u.db_mmio.data,
			.type = PCIE_EPF_DOORBELL_EMBEDDED,
			.bar = doorbell->bar,
			.offset = (doorbell->bar == PCIE_EPF_NO_BAR) ? 0 : doorbell->bar_offset,
		};
	}

	/* The doorbell notification reads num_db from an ISR */
	epc = epf->epc->data;
	key = k_spin_lock(&epc->epf_lock);
	epf->db_msg = msg;
	epf->num_db = num_db;
	k_spin_unlock(&epc->epf_lock, key);

out:
	k_free(res);
	return ret;
}

int pcie_epf_alloc_doorbell(struct pcie_epf_device *epf, uint16_t num_db)
{
	int ret;

	if (epf == NULL || epf->epc == NULL || num_db == 0U) {
		return -EINVAL;
	}

	if (epf->db_msg != NULL) {
		return -EBUSY;
	}

	/* Zephyr has no platform MSI domain: only the embedded doorbell */
	ret = pcie_epf_alloc_doorbell_embedded(epf, num_db);
	if (ret != 0) {
		LOG_ERR("Failed to allocate doorbell: %d", ret);
	}

	return ret;
}

void pcie_epf_free_doorbell(struct pcie_epf_device *epf)
{
	struct pcie_epf_doorbell_msg *msg;
	struct pcie_epc_ctrl *epc;
	k_spinlock_key_t key;

	if (epf == NULL || epf->epc == NULL || epf->db_msg == NULL) {
		return;
	}

	/* A running notification returns before the messages are freed */
	epc = epf->epc->data;
	key = k_spin_lock(&epc->epf_lock);
	msg = epf->db_msg;
	epf->db_msg = NULL;
	epf->num_db = 0;
	k_spin_unlock(&epc->epf_lock, key);

	k_free(msg);
}

void *pcie_epf_alloc_space(struct pcie_epf_device *epf, int barno, size_t size, size_t align)
{
	struct pcie_epf_bar *bar;
	void *space;
	uintptr_t phys_addr;

	if (epf == NULL || barno < 0 || barno >= PCIE_CONF_BAR_COUNT) {
		return NULL;
	}

	if (size < 128U) {
		size = 128U;
	}

	if (align != 0U && !IS_POWER_OF_TWO(align)) {
		return NULL;
	}

	size = (size_t)NHPOT(MAX(size, align));
	if (size == 0U) {
		return NULL;
	}

	bar = epf->bar;

	space = pcie_epc_dma_memalign(epf->epc, align, size);
	if (space == NULL) {
		LOG_ERR("Failed to allocate mem space");
		return NULL;
	}
	/* Like the Linux coherent allocation: unused registers read as zero (e.g. test CAPS) */
	memset(space, 0, size);

	phys_addr = k_mem_phys_addr(space);

	bar[barno].phys_addr = phys_addr;
	bar[barno].addr = space;
	bar[barno].size = size;
	bar[barno].barno = barno;
	bar[barno].flags |=
		(size > UINT32_MAX) ? PCIE_CONF_BAR_MEM_TYPE_64 : PCIE_CONF_BAR_MEM_TYPE_32;

	return space;
}
