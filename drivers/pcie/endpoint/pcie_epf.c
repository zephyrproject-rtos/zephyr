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

	if (epf == NULL || epf->epc == NULL || addr == NULL || barno < 0 ||
	    barno >= PCIE_CONF_BAR_COUNT) {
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

void *pcie_epf_alloc_space(struct pcie_epf_device *epf, int barno, size_t size, size_t align)
{
	struct pcie_epf_bar *bar;
	void *space;
	uintptr_t phys_addr;

	if (epf == NULL || epf->epc == NULL || barno < 0 || barno >= PCIE_CONF_BAR_COUNT) {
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
