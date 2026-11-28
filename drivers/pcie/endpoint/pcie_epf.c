/*
 * SPDX-FileCopyrightText: Copyright 2020 The Apache Software Foundation
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Ported and modified for Zephyr from Apache NuttX 13.1.0
 * (2b5c0de5e933281c209f954a63b99cf10c132346).
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/drivers/pci/pci_epf.c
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
#include <zephyr/drivers/pcie/endpoint/pcie_epf.h>
#include <zephyr/kernel/mm.h>

LOG_MODULE_DECLARE(pcie_epc, CONFIG_PCIE_EP_LOG_LEVEL);

void pcie_epfdev_free_space(struct pcie_epf_device *epf, int barno, void *addr)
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

void *pcie_epfdev_alloc_space(struct pcie_epf_device *epf, int barno, size_t size, size_t align)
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

	/*
	 * A BAR decodes a naturally aligned window, and controllers that
	 * translate inbound accesses by masking the address need the backing
	 * memory aligned to the BAR size (Linux gets this implicitly from
	 * dma_alloc_coherent). size is a power of two no smaller than align.
	 */
	space = pcie_epc_dma_memalign(epf->epc, size, size);
	if (space == NULL) {
		LOG_ERR("Failed to allocate mem space");
		return NULL;
	}

	/*
	 * The heap only aligns the virtual address. With an MMU the physical
	 * address differs by K_MEM_VIRT_OFFSET, which need not be a multiple
	 * of the BAR size, so check the address the host will be given.
	 */
	phys_addr = k_mem_phys_addr(space);
	if (!IS_ALIGNED(phys_addr, size)) {
		LOG_ERR("BAR%d physical address 0x%lx not aligned to 0x%zx", barno,
			(unsigned long)phys_addr, size);
		pcie_epc_dma_free(epf->epc, space);
		return NULL;
	}

	/* Like the Linux coherent allocation: unused registers read as zero (e.g. test CAPS) */
	memset(space, 0, size);

	bar[barno].phys_addr = phys_addr;
	bar[barno].addr = space;
	bar[barno].size = size;
	bar[barno].barno = barno;
	bar[barno].flags |=
		(size > UINT32_MAX) ? PCIE_CONF_BAR_MEM_TYPE_64 : PCIE_CONF_BAR_MEM_TYPE_32;

	return space;
}
