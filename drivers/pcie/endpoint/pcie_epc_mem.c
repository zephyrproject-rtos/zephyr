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
 * Ported from NuttX drivers/pci/pci_epc_mem.c (tag:nuttx-13.1.0)
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epc.h>

LOG_MODULE_DECLARE(pcie_epc, CONFIG_PCIE_EP_LOG_LEVEL);

static struct pcie_epc_mem *pcie_epc_mem_find(const struct device *dev, uintptr_t phys_addr)
{
	struct pcie_epc_ctrl *epc = dev->data;

	for (unsigned int i = 0; i < epc->num_windows; i++) {
		if (phys_addr >= epc->mem[i].phys_base &&
		    phys_addr < epc->mem[i].phys_base + epc->mem[i].size) {
			return &epc->mem[i];
		}
	}

	return NULL;
}

int pcie_epc_mem_multi_init(const struct device *dev, struct pcie_epc_mem *mem,
			    unsigned int num_windows)
{
	struct pcie_epc_ctrl *epc;

	if (dev == NULL || mem == NULL || num_windows == 0U) {
		return -EINVAL;
	}

	for (unsigned int i = 0; i < num_windows; i++) {
		size_t pages;

		if (mem[i].page_size == 0U || mem[i].bitmap == NULL) {
			return -EINVAL;
		}

		pages = mem[i].size / mem[i].page_size;
		if (pages == 0U || pages > mem[i].bitmap->num_bits) {
			return -EINVAL;
		}

		if (pages < mem[i].bitmap->num_bits) {
			int ret = sys_bitarray_set_region(mem[i].bitmap,
							  mem[i].bitmap->num_bits - pages, pages);

			if (ret != 0) {
				return ret;
			}
		}
		mem[i].pages = pages;
	}

	epc = dev->data;
	epc->mem = mem;
	epc->num_windows = num_windows;
	return 0;
}

void pcie_epc_mem_exit(const struct device *dev)
{
	struct pcie_epc_ctrl *epc = dev->data;

	for (unsigned int i = 0U; i < epc->num_windows; i++) {
		struct pcie_epc_mem *mem = &epc->mem[i];
		int ret = sys_bitarray_clear_region(mem->bitmap, mem->bitmap->num_bits, 0U);

		__ASSERT_NO_MSG(ret == 0);
		ARG_UNUSED(ret);
		mem->pages = 0U;
	}

	epc->mem = NULL;
	epc->num_windows = 0;
}

static size_t pcie_epc_mem_page_count(size_t size, size_t page_size)
{
	return size == 0U ? 0U : 1U + (size - 1U) / page_size;
}

void *pcie_epc_mem_alloc_addr(const struct device *dev, uintptr_t *phys, size_t size)
{
	struct pcie_epc_ctrl *epc = dev->data;

	for (unsigned int i = 0; i < epc->num_windows; i++) {
		struct pcie_epc_mem *mem = &epc->mem[i];
		size_t pages = pcie_epc_mem_page_count(size, mem->page_size);
		size_t pageno;

		if (pages == 0U || pages > mem->pages) {
			continue;
		}

		if (sys_bitarray_alloc(mem->bitmap, pages, &pageno) == 0) {
			*phys = mem->phys_base + pageno * mem->page_size;
			return (uint8_t *)mem->virt_base + pageno * mem->page_size;
		}
	}

	return NULL;
}

void pcie_epc_mem_free_addr(const struct device *dev, uintptr_t phys_addr, size_t size)
{
	struct pcie_epc_mem *mem;
	size_t pageno;
	size_t pages;

	mem = pcie_epc_mem_find(dev, phys_addr);
	if (mem == NULL) {
		LOG_ERR("Failed to get matching window");
		return;
	}

	pageno = (phys_addr - mem->phys_base) / mem->page_size;
	pages = pcie_epc_mem_page_count(size, mem->page_size);

	if (pages == 0U || pageno >= mem->pages || pages > mem->pages - pageno) {
		return;
	}

	int ret = sys_bitarray_free(mem->bitmap, pages, pageno);

	if (ret != 0) {
		LOG_ERR("Failed to free outbound window pages: %d", ret);
	}
}
