/*
 * SPDX-FileCopyrightText: Copyright 2020 The Apache Software Foundation
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Ported and modified for Zephyr from Apache NuttX 13.1.0
 * (2b5c0de5e933281c209f954a63b99cf10c132346).
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/drivers/pci/pci_epf_test.c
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
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epc.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epf.h>

#include "pcie_epf_test.h"

LOG_MODULE_REGISTER(pcie_epf_test, CONFIG_PCIE_EP_LOG_LEVEL);

#define PCIE_EPF_TEST_IRQ_TYPE_LEGACY 0U
#define PCIE_EPF_TEST_IRQ_TYPE_MSI    1U
#define PCIE_EPF_TEST_IRQ_TYPE_MSIX   2U

#define PCIE_EPF_TEST_COMMAND_RAISE_LEGACY_IRQ 0U
#define PCIE_EPF_TEST_COMMAND_RAISE_MSI_IRQ    1U
#define PCIE_EPF_TEST_COMMAND_RAISE_MSIX_IRQ   2U
#define PCIE_EPF_TEST_COMMAND_READ             3U
#define PCIE_EPF_TEST_COMMAND_WRITE            4U
#define PCIE_EPF_TEST_COMMAND_COPY             5U

#define PCIE_EPF_TEST_STATUS_SUCCESS(index)   BIT(2U * (index))
#define PCIE_EPF_TEST_STATUS_FAIL(index)      BIT(2U * (index) + 1U)
#define PCIE_EPF_TEST_STATUS_IRQ_RAISED       BIT(6)
#define PCIE_EPF_TEST_STATUS_SRC_ADDR_INVALID BIT(7)
#define PCIE_EPF_TEST_STATUS_DST_ADDR_INVALID BIT(8)

#define PCIE_EPF_TEST_FLAG_USE_DMA BIT(0)

#define PCIE_EPF_TEST_WORK_PERIOD K_MSEC(10)

#define PCIE_EPF_TEST_INTERRUPT_INTA 1U

/* MSI-X table entry size defined by the PCIe specification */
#define PCIE_MSIX_TABLE_ENTRY_SIZE 16U

#define PCI_CLASS_OTHERS 0xff

struct pcie_epf_test_reg {
	uint32_t magic;
	uint32_t command;
	uint32_t status;
	uint64_t src_addr;
	uint64_t dst_addr;
	uint32_t size;
	uint32_t checksum;
	uint32_t irq_type;
	uint32_t irq_number;
	uint32_t flags;
} __packed;

struct pcie_epf_test {
	struct pcie_epf_device epf;
	uint32_t programmed_bars;
	int test_reg_bar;
	size_t msix_table_offset;
	struct k_work_delayable work;
	/* Programs the function when the EPC reports its core initialization */
	struct k_work core_init_work;
	struct pcie_epf_header header;
	int bar_size[PCIE_CONF_BAR_COUNT];
};

static void pcie_epf_test_unbind(struct pcie_epf_device *epf);
static int pcie_epf_test_bind(struct pcie_epf_device *epf);
static int pcie_epf_test_setup(struct pcie_epf_device *epf);
static void pcie_epf_test_core_init(struct pcie_epf_device *epf);
static void pcie_epf_test_link_up(struct pcie_epf_device *epf);

static const struct pcie_epf_ops g_pcie_epf_test_ops = {
	.unbind = pcie_epf_test_unbind,
	.bind = pcie_epf_test_bind,
};

static const struct pcie_epc_event_ops g_pcie_epf_test_event_ops = {
	.core_init = pcie_epf_test_core_init,
	.link_up = pcie_epf_test_link_up,
};

static struct pcie_epf_test g_pcie_epf_test[CONFIG_SAMPLE_PCIE_EPF_TEST_FUNC_COUNT];

/* Equivalent of the Linux crc32_le(~0, buf, size) used by the host side
 * pci_endpoint_test driver.
 */
static uint32_t pcie_epf_test_crc32(const void *buf, size_t size)
{
	return ~crc32_ieee_update(0, buf, size);
}

static int pcie_epf_test_transfer(void *dst, const void *src, size_t size)
{
	volatile uint8_t *d = dst;
	const volatile uint8_t *s = src;
	uintptr_t addresses = (uintptr_t)dst | (uintptr_t)src;

	if (!IS_ALIGNED(addresses, sizeof(uint32_t))) {
		return -EINVAL;
	}

	if (IS_ALIGNED(addresses, sizeof(uint64_t))) {
		while (size >= sizeof(uint64_t)) {
			*(volatile uint64_t *)d = *(const volatile uint64_t *)s;
			d += sizeof(uint64_t);
			s += sizeof(uint64_t);
			size -= sizeof(uint64_t);
		}
	}
	while (size >= sizeof(uint32_t)) {
		*(volatile uint32_t *)d = *(const volatile uint32_t *)s;
		d += sizeof(uint32_t);
		s += sizeof(uint32_t);
		size -= sizeof(uint32_t);
	}

	return 0;
}

static void pcie_epf_test_release_bar(struct pcie_epf_test *test, int32_t bar)
{
	struct pcie_epf_device *epf = &test->epf;

	if ((test->programmed_bars & BIT(bar)) != 0U) {
		pcie_epc_clear_bar(epf->epc, epf->funcno, &epf->bar[bar]);
		test->programmed_bars &= ~BIT(bar);
	}
	pcie_epfdev_free_space(epf, bar, epf->bar[bar].addr);
}

static void pcie_epf_test_release_bars(struct pcie_epf_test *test)
{
	for (int32_t bar = 0; bar < PCIE_CONF_BAR_COUNT; bar++) {
		pcie_epf_test_release_bar(test, bar);
	}
}

static int pcie_epf_test_copy(struct pcie_epf_test *test, size_t size)
{
	struct pcie_epf_device *epf = &test->epf;
	const struct device *epc = epf->epc;
	volatile struct pcie_epf_test_reg *reg = epf->bar[test->test_reg_bar].addr;
	const uint64_t pci_src_addr = reg->src_addr;
	const uint64_t pci_dst_addr = reg->dst_addr;
	void *vsrc_addr;
	void *vdst_addr;
	uintptr_t src_addr;
	uintptr_t dst_addr;
	int ret;

	vsrc_addr = pcie_epc_mem_alloc_addr(epc, &src_addr, size);
	if (vsrc_addr == NULL) {
		LOG_ERR("Failed to allocate source address");
		reg->status = PCIE_EPF_TEST_STATUS_SRC_ADDR_INVALID;
		return -ENOMEM;
	}

	ret = pcie_epc_map_addr(epc, epf->funcno, src_addr, pci_src_addr, size);
	if (ret < 0) {
		LOG_ERR("Failed to map source address");
		reg->status = PCIE_EPF_TEST_STATUS_SRC_ADDR_INVALID;
		goto err_src_addr;
	}

	vdst_addr = pcie_epc_mem_alloc_addr(epc, &dst_addr, size);
	if (vdst_addr == NULL) {
		LOG_ERR("Failed to allocate destination address");
		reg->status = PCIE_EPF_TEST_STATUS_DST_ADDR_INVALID;
		ret = -ENOMEM;
		goto err_src_map_addr;
	}

	ret = pcie_epc_map_addr(epc, epf->funcno, dst_addr, pci_dst_addr, size);
	if (ret < 0) {
		LOG_ERR("Failed to map destination address");
		reg->status = PCIE_EPF_TEST_STATUS_DST_ADDR_INVALID;
		goto err_dst_addr;
	}

	ret = pcie_epf_test_transfer(vdst_addr, vsrc_addr, size);
	pcie_epc_unmap_addr(epc, epf->funcno, dst_addr);

err_dst_addr:
	pcie_epc_mem_free_addr(epc, dst_addr, size);
err_src_map_addr:
	pcie_epc_unmap_addr(epc, epf->funcno, src_addr);
err_src_addr:
	pcie_epc_mem_free_addr(epc, src_addr, size);
	return ret;
}

static int pcie_epf_test_read(struct pcie_epf_test *test, size_t size)
{
	struct pcie_epf_device *epf = &test->epf;
	const struct device *epc = epf->epc;
	volatile struct pcie_epf_test_reg *reg = epf->bar[test->test_reg_bar].addr;
	const uint64_t pci_src_addr = reg->src_addr;
	const uint32_t checksum = reg->checksum;
	void *vsrc_addr;
	uintptr_t src_addr;
	void *buf;
	int ret;

	vsrc_addr = pcie_epc_mem_alloc_addr(epc, &src_addr, size);
	if (vsrc_addr == NULL) {
		LOG_ERR("Failed to allocate address");
		reg->status = PCIE_EPF_TEST_STATUS_SRC_ADDR_INVALID;
		return -ENOMEM;
	}

	ret = pcie_epc_map_addr(epc, epf->funcno, src_addr, pci_src_addr, size);
	if (ret < 0) {
		LOG_ERR("Failed to map address");
		reg->status = PCIE_EPF_TEST_STATUS_SRC_ADDR_INVALID;
		goto err_addr;
	}

	buf = pcie_epc_dma_alloc(epc, size);
	if (buf == NULL) {
		ret = -ENOMEM;
		goto err_map_addr;
	}

	ret = pcie_epf_test_transfer(buf, vsrc_addr, size);
	if (ret == 0 && checksum != pcie_epf_test_crc32(buf, size)) {
		ret = -EIO;
	}

	pcie_epc_dma_free(epc, buf);

err_map_addr:
	pcie_epc_unmap_addr(epc, epf->funcno, src_addr);
err_addr:
	pcie_epc_mem_free_addr(epc, src_addr, size);

	return ret;
}

static int pcie_epf_test_write(struct pcie_epf_test *test, size_t size)
{
	struct pcie_epf_device *epf = &test->epf;
	const struct device *epc = epf->epc;
	volatile struct pcie_epf_test_reg *reg = epf->bar[test->test_reg_bar].addr;
	const uint64_t pci_dst_addr = reg->dst_addr;
	void *vdst_addr;
	uintptr_t dst_addr;
	void *buf;
	int ret;

	vdst_addr = pcie_epc_mem_alloc_addr(epc, &dst_addr, size);
	if (vdst_addr == NULL) {
		LOG_ERR("Failed to allocate address");
		reg->status = PCIE_EPF_TEST_STATUS_DST_ADDR_INVALID;
		return -ENOMEM;
	}

	ret = pcie_epc_map_addr(epc, epf->funcno, dst_addr, pci_dst_addr, size);
	if (ret < 0) {
		LOG_ERR("Failed to map address");
		reg->status = PCIE_EPF_TEST_STATUS_DST_ADDR_INVALID;
		goto err_addr;
	}

	buf = pcie_epc_dma_alloc(epc, size);
	if (buf == NULL) {
		ret = -ENOMEM;
		goto err_map_addr;
	}

	memset(buf, 0xa5, size);

	ret = pcie_epf_test_transfer(vdst_addr, buf, size);
	if (ret == 0) {
		reg->checksum = pcie_epf_test_crc32(buf, size);
	}

	pcie_epc_dma_free(epc, buf);

err_map_addr:
	pcie_epc_unmap_addr(epc, epf->funcno, dst_addr);
err_addr:
	pcie_epc_mem_free_addr(epc, dst_addr, size);

	return ret;
}

static void pcie_epf_test_raise_irq(struct pcie_epf_test *test, uint32_t irq_type, uint32_t irq)
{
	struct pcie_epf_device *epf = &test->epf;
	const struct device *epc = epf->epc;
	volatile struct pcie_epf_test_reg *reg = epf->bar[test->test_reg_bar].addr;
	enum pcie_epc_irq_type type;
	int ret;

	switch (irq_type) {
	case PCIE_EPF_TEST_IRQ_TYPE_LEGACY:
		type = PCIE_EPC_IRQ_LEGACY;
		irq = 0U;
		break;
	case PCIE_EPF_TEST_IRQ_TYPE_MSI:
		type = PCIE_EPC_IRQ_MSI;
		break;
	case PCIE_EPF_TEST_IRQ_TYPE_MSIX:
		type = PCIE_EPC_IRQ_MSIX;
		break;
	default:
		return;
	}

	if (type != PCIE_EPC_IRQ_LEGACY) {
		int count = (type == PCIE_EPC_IRQ_MSI) ? pcie_epc_get_msi(epc, epf->funcno)
						       : pcie_epc_get_msix(epc, epf->funcno);

		if (count <= 0 || irq == 0U || irq > (uint32_t)count || irq > UINT16_MAX) {
			LOG_ERR("Invalid IRQ vector %u for type %u", irq, irq_type);
			return;
		}
	}

	/* Make the status visible before interrupting the host. */
	reg->status |= PCIE_EPF_TEST_STATUS_IRQ_RAISED;
	ret = pcie_epc_raise_irq(epc, epf->funcno, type, (uint16_t)irq);
	if (ret != 0) {
		reg->status &= ~PCIE_EPF_TEST_STATUS_IRQ_RAISED;
		LOG_ERR("Failed to raise IRQ: %d", ret);
	}
}

static void pcie_epf_test_run_transfer(struct pcie_epf_test *test, size_t size, uint32_t cmd_bit)
{
	static int (*const transfers[])(struct pcie_epf_test *test, size_t size) = {
		pcie_epf_test_read,
		pcie_epf_test_write,
		pcie_epf_test_copy,
	};
	uint32_t index = cmd_bit - PCIE_EPF_TEST_COMMAND_READ;
	volatile struct pcie_epf_test_reg *reg = test->epf.bar[test->test_reg_bar].addr;
	int ret = -EINVAL;

	if ((reg->flags & PCIE_EPF_TEST_FLAG_USE_DMA) == 0U && size > 0U &&
	    IS_ALIGNED(size, sizeof(uint32_t))) {
		ret = transfers[index](test, size);
	}

	reg->status |=
		(ret == 0) ? PCIE_EPF_TEST_STATUS_SUCCESS(index) : PCIE_EPF_TEST_STATUS_FAIL(index);
}

static void pcie_epf_test_cmd_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct pcie_epf_test *test = CONTAINER_OF(dwork, struct pcie_epf_test, work);
	volatile struct pcie_epf_test_reg *reg = test->epf.bar[test->test_reg_bar].addr;
	uint32_t command;
	uint32_t irq_type;
	uint32_t irq_number;
	size_t size;

	if (reg == NULL || (test->programmed_bars & BIT(test->test_reg_bar)) == 0U) {
		return;
	}

	command = reg->command;
	if (command == 0U) {
		goto reset_handler;
	}

	irq_type = reg->irq_type;
	irq_number = reg->irq_number;
	size = reg->size;
	reg->command = 0;
	reg->status = 0;

	if (irq_type > PCIE_EPF_TEST_IRQ_TYPE_MSIX) {
		LOG_ERR("Failed to detect IRQ type");
		goto reset_handler;
	}

	if ((command & BIT(PCIE_EPF_TEST_COMMAND_RAISE_LEGACY_IRQ)) != 0U) {
		irq_type = PCIE_EPF_TEST_IRQ_TYPE_LEGACY;
		irq_number = 0U;
	} else if ((command & BIT(PCIE_EPF_TEST_COMMAND_WRITE)) != 0U) {
		pcie_epf_test_run_transfer(test, size, PCIE_EPF_TEST_COMMAND_WRITE);
	} else if ((command & BIT(PCIE_EPF_TEST_COMMAND_READ)) != 0U) {
		pcie_epf_test_run_transfer(test, size, PCIE_EPF_TEST_COMMAND_READ);
	} else if ((command & BIT(PCIE_EPF_TEST_COMMAND_COPY)) != 0U) {
		pcie_epf_test_run_transfer(test, size, PCIE_EPF_TEST_COMMAND_COPY);
	} else if ((command & BIT(PCIE_EPF_TEST_COMMAND_RAISE_MSI_IRQ)) != 0U) {
		irq_type = PCIE_EPF_TEST_IRQ_TYPE_MSI;
	} else if ((command & BIT(PCIE_EPF_TEST_COMMAND_RAISE_MSIX_IRQ)) != 0U) {
		irq_type = PCIE_EPF_TEST_IRQ_TYPE_MSIX;
	} else {
		LOG_DBG("Unknown command: %#x", command);
		goto reset_handler;
	}

	pcie_epf_test_raise_irq(test, irq_type, irq_number);

reset_handler:
	k_work_schedule(&test->work, PCIE_EPF_TEST_WORK_PERIOD);
}

static void pcie_epf_test_unbind(struct pcie_epf_device *epf)
{
	struct pcie_epf_test *test = CONTAINER_OF(epf, struct pcie_epf_test, epf);
	struct k_work_sync sync;

	k_work_cancel_sync(&test->core_init_work, &sync);
	k_work_cancel_delayable_sync(&test->work, &sync);
	pcie_epf_test_release_bars(test);
}

static int pcie_epf_test_set_bar(struct pcie_epf_device *epf)
{
	struct pcie_epf_test *test = CONTAINER_OF(epf, struct pcie_epf_test, epf);
	const struct device *epc = epf->epc;
	int bar;
	int add;
	int ret;

	for (bar = 0; bar < PCIE_CONF_BAR_COUNT; bar += add) {
		add = PCIE_CONF_BAR_64(epf->bar[bar].flags) ? 2 : 1;

		if (epf->bar[bar].addr == NULL) {
			continue;
		}

		ret = pcie_epc_set_bar(epc, epf->funcno, &epf->bar[bar]);
		if (ret < 0) {
			LOG_ERR("Failed to set BAR%d", bar);
			if (bar == test->test_reg_bar) {
				return ret;
			}
			pcie_epf_test_release_bar(test, bar);
			continue;
		}
		test->programmed_bars |= BIT(bar);
	}

	return 0;
}

static void pcie_epf_test_core_init(struct pcie_epf_device *epf)
{
	struct pcie_epf_test *test = CONTAINER_OF(epf, struct pcie_epf_test, epf);

	(void)k_work_submit(&test->core_init_work);
}

static void pcie_epf_test_core_init_handler(struct k_work *work)
{
	struct pcie_epf_test *test = CONTAINER_OF(work, struct pcie_epf_test, core_init_work);

	if (pcie_epf_test_setup(&test->epf) == 0) {
		k_work_schedule(&test->work, PCIE_EPF_TEST_WORK_PERIOD);
	} else {
		pcie_epf_test_release_bars(test);
	}
}

static int pcie_epf_test_setup(struct pcie_epf_device *epf)
{
	struct pcie_epf_header *header = epf->header;
	const struct pcie_epc_features *features;
	struct pcie_epf_test *test = CONTAINER_OF(epf, struct pcie_epf_test, epf);
	const struct device *epc = epf->epc;
	bool msix_capable = false;
	bool msi_capable = false;
	int ret;

	if (epf->bar[test->test_reg_bar].addr == NULL) {
		return -EINVAL;
	}

	features = pcie_epc_get_features(epc, epf->funcno);
	if (features != NULL) {
		msix_capable = features->msix_capable;
		msi_capable = features->msi_capable;
	}

	ret = pcie_epc_write_header(epc, epf->funcno, header);
	if (ret < 0) {
		LOG_ERR("Configuration header write failed");
		return ret;
	}

	ret = pcie_epf_test_set_bar(epf);
	if (ret < 0) {
		return ret;
	}

	if (msi_capable) {
		ret = pcie_epc_set_msi(epc, epf->funcno, epf->msi_interrupts);
		if (ret < 0) {
			LOG_ERR("MSI configuration failed");
			return ret;
		}
	}

	if (msix_capable) {
		ret = pcie_epc_set_msix(epc, epf->funcno, epf->msix_interrupts, test->test_reg_bar,
					test->msix_table_offset);
		if (ret < 0) {
			LOG_ERR("MSI-X configuration failed");
			return ret;
		}
	}

	return 0;
}

static void pcie_epf_test_link_up(struct pcie_epf_device *epf)
{
	struct pcie_epf_test *test = CONTAINER_OF(epf, struct pcie_epf_test, epf);

	(void)k_work_schedule(&test->work, PCIE_EPF_TEST_WORK_PERIOD);
}

static int pcie_epf_test_alloc_bar(struct pcie_epf_device *epf, int bar, size_t size,
				   const struct pcie_epc_features *features)
{
	uint64_t fixed_size = features->bar_fixed_size[bar];

	if (fixed_size != 0U) {
		if (fixed_size > SIZE_MAX) {
			return -ENOMEM;
		}
		size = (size_t)fixed_size;
	}

	if (pcie_epfdev_alloc_space(epf, bar, size, features->align) == NULL) {
		return -ENOMEM;
	}

	if (fixed_size != 0U) {
		/* The allocation may be rounded up, but the BAR size must match the hardware */
		epf->bar[bar].size = size;
	}

	return 0;
}

static int pcie_epf_test_alloc_space(struct pcie_epf_device *epf)
{
	const struct pcie_epc_features *features;
	struct pcie_epf_test *test = CONTAINER_OF(epf, struct pcie_epf_test, epf);
	const struct device *epc = epf->epc;
	int test_reg_bar = test->test_reg_bar;
	size_t msix_table_size = 0;
	size_t test_reg_bar_size;
	size_t test_reg_size;
	bool bar_fixed_64bit;
	size_t pba_size = 0;
	bool msix_capable;
	size_t bar_size;
	int bar;
	int add;

	features = pcie_epc_get_features(epc, epf->funcno);
	test_reg_bar_size = ROUND_UP(sizeof(struct pcie_epf_test_reg), 128);
	msix_capable = features->msix_capable;
	if (msix_capable) {
		msix_table_size = PCIE_MSIX_TABLE_ENTRY_SIZE * epf->msix_interrupts;
		test->msix_table_offset = test_reg_bar_size;

		/* Align to QWORD or 8 Bytes */
		pba_size = ROUND_UP(DIV_ROUND_UP(epf->msix_interrupts, 8), 8);
	}

	test_reg_size = test_reg_bar_size + msix_table_size + pba_size;
	if (features->bar_fixed_size[test_reg_bar] != 0U &&
	    test_reg_size > features->bar_fixed_size[test_reg_bar]) {
		LOG_ERR("Test registers do not fit in fixed-size BAR%d", test_reg_bar);
		return -ENOMEM;
	}

	for (bar = 0; bar < PCIE_CONF_BAR_COUNT; bar += add) {
		bar_fixed_64bit = (features->bar_fixed_64bit & BIT(bar)) != 0U;
		if (bar_fixed_64bit) {
			epf->bar[bar].flags |= PCIE_CONF_BAR_MEM_TYPE_64;
		}

		add = PCIE_CONF_BAR_64(epf->bar[bar].flags) ? 2 : 1;
		if ((features->bar_reserved & BIT(bar)) != 0U) {
			continue;
		}

		bar_size = test->bar_size[bar];
		if (bar == test_reg_bar) {
			bar_size = MAX(bar_size, test_reg_size);
		}

		if (pcie_epf_test_alloc_bar(epf, bar, bar_size, features) < 0) {
			LOG_ERR("Failed to allocate space for BAR%d", bar);
			if (bar == test_reg_bar) {
				return -ENOMEM;
			}
		}
	}

	return 0;
}

static int pcie_epf_test_bind(struct pcie_epf_device *epf)
{
	const struct pcie_epc_features *features;
	struct pcie_epf_test *test = CONTAINER_OF(epf, struct pcie_epf_test, epf);
	const struct device *epc = epf->epc;
	int ret;

	features = pcie_epc_get_features(epc, epf->funcno);
	if (features == NULL) {
		LOG_ERR("features not implemented");
		return -ENOTSUP;
	}

	test->header.interrupt_pin = (uint8_t)(PCIE_EPF_TEST_INTERRUPT_INTA + epf->funcno);
	test->test_reg_bar = pcie_epc_get_first_free_bar(features);
	if (test->test_reg_bar < 0) {
		return -EINVAL;
	}

	ret = pcie_epf_test_alloc_space(epf);
	if (ret < 0) {
		goto err;
	}

	if (!features->core_init_notifier) {
		ret = pcie_epf_test_setup(epf);
		if (ret < 0) {
			goto err;
		}
	}

	if (!features->linkup_notifier && !features->core_init_notifier) {
		k_work_schedule(&test->work, PCIE_EPF_TEST_WORK_PERIOD);
	}

	return 0;

err:
	pcie_epf_test_release_bars(test);

	return ret;
}

static void pcie_epf_test_init(struct pcie_epf_test *test)
{
	struct pcie_epf_device *epf = &test->epf;

	memset(test, 0, sizeof(*test));

	test->header.vendorid = 0x104c;
	test->header.deviceid = 0xb500;
	test->header.baseclass_code = PCI_CLASS_OTHERS;
	test->bar_size[0] = 1024;
	test->bar_size[1] = 512;
	test->bar_size[2] = 1024;
	test->bar_size[3] = 16384;
	test->bar_size[4] = 131072;
	test->bar_size[5] = 1048576;

	k_work_init_delayable(&test->work, pcie_epf_test_cmd_handler);
	k_work_init(&test->core_init_work, pcie_epf_test_core_init_handler);

	epf->header = &test->header;
	epf->msi_interrupts = 1;
	epf->msix_interrupts = 32;
	epf->ops = &g_pcie_epf_test_ops;
	epf->event_ops = &g_pcie_epf_test_event_ops;
}

int pcie_epf_test_add(const struct device *epc)
{
	int ret;
	int i;

	for (i = 0; i < CONFIG_SAMPLE_PCIE_EPF_TEST_FUNC_COUNT; i++) {
		if (g_pcie_epf_test[i].epf.epc != NULL) {
			ret = -EBUSY;
			goto err;
		}

		pcie_epf_test_init(&g_pcie_epf_test[i]);
		ret = pcie_epc_add_epfdev(epc, &g_pcie_epf_test[i].epf);
		if (ret < 0) {
			LOG_ERR("func %d bind error", i);
			goto err;
		}
	}

	return 0;

err:
	while (i-- > 0) {
		int err = pcie_epc_remove_epfdev(epc, &g_pcie_epf_test[i].epf);

		if (err != 0) {
			LOG_ERR("func %d removal failed: %d", i, err);
		}
	}

	return ret;
}

void pcie_epf_test_remove(const struct device *epc)
{
	int i;

	for (i = 0; i < CONFIG_SAMPLE_PCIE_EPF_TEST_FUNC_COUNT; i++) {
		int err = pcie_epc_remove_epfdev(epc, &g_pcie_epf_test[i].epf);

		if (err != 0) {
			LOG_ERR("func %d removal failed: %d", i, err);
		}
	}
}
