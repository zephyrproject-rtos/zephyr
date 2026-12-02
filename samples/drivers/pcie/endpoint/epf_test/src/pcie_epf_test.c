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
 * Copyright The Zephyr Project Contributors
 *

 * Ported from NuttX 13.1.0 (2b5c0de5e933281c209f954a63b99cf10c132346).
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/drivers/pci/pci_epf_test.c
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epc.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epf.h>

LOG_MODULE_REGISTER(pcie_epf_test, CONFIG_PCIE_EP_LOG_LEVEL);

#define PCIE_EPF_TEST_IRQ_TYPE_LEGACY 0
#define PCIE_EPF_TEST_IRQ_TYPE_MSI    1
#define PCIE_EPF_TEST_IRQ_TYPE_MSIX   2

#define PCIE_EPF_TEST_COMMAND_RAISE_LEGACY_IRQ BIT(0)
#define PCIE_EPF_TEST_COMMAND_RAISE_MSI_IRQ    BIT(1)
#define PCIE_EPF_TEST_COMMAND_RAISE_MSIX_IRQ   BIT(2)
#define PCIE_EPF_TEST_COMMAND_READ             BIT(3)
#define PCIE_EPF_TEST_COMMAND_WRITE            BIT(4)
#define PCIE_EPF_TEST_COMMAND_COPY             BIT(5)
#define PCIE_EPF_TEST_COMMAND_ENABLE_DOORBELL  BIT(6)
#define PCIE_EPF_TEST_COMMAND_DISABLE_DOORBELL BIT(7)

#define PCIE_EPF_TEST_STATUS_READ_SUCCESS     BIT(0)
#define PCIE_EPF_TEST_STATUS_READ_FAIL        BIT(1)
#define PCIE_EPF_TEST_STATUS_WRITE_SUCCESS    BIT(2)
#define PCIE_EPF_TEST_STATUS_WRITE_FAIL       BIT(3)
#define PCIE_EPF_TEST_STATUS_COPY_SUCCESS     BIT(4)
#define PCIE_EPF_TEST_STATUS_COPY_FAIL        BIT(5)
#define PCIE_EPF_TEST_STATUS_IRQ_RAISED       BIT(6)
#define PCIE_EPF_TEST_STATUS_SRC_ADDR_INVALID BIT(7)
#define PCIE_EPF_TEST_STATUS_DST_ADDR_INVALID BIT(8)
#define PCIE_EPF_TEST_STATUS_DOORBELL_SUCCESS         BIT(9)
#define PCIE_EPF_TEST_STATUS_DOORBELL_ENABLE_SUCCESS  BIT(10)
#define PCIE_EPF_TEST_STATUS_DOORBELL_ENABLE_FAIL     BIT(11)
#define PCIE_EPF_TEST_STATUS_DOORBELL_DISABLE_SUCCESS BIT(12)
#define PCIE_EPF_TEST_STATUS_DOORBELL_DISABLE_FAIL    BIT(13)

#define PCIE_EPF_TEST_CAP_MSI                     BIT(1)
#define PCIE_EPF_TEST_CAP_MSIX                    BIT(2)
#define PCIE_EPF_TEST_CAP_DYNAMIC_INBOUND_MAPPING BIT(5)
#define PCIE_EPF_TEST_CAP_BAR0_RESERVED           BIT(6)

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
	uint32_t caps;
	uint32_t doorbell_bar;
	uint32_t doorbell_offset;
	uint32_t doorbell_data;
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
	/* Answers a doorbell, which arrives in an ISR */
	struct k_work doorbell_work;
	/* BAR temporarily mapped onto the doorbell target */
	struct pcie_epf_bar db_bar;
	bool db_bar_programmed;
};

static void pcie_epf_test_unbind(struct pcie_epf_device *epf);
static int pcie_epf_test_bind(struct pcie_epf_device *epf);
static int pcie_epf_test_setup(struct pcie_epf_device *epf);
static void pcie_epf_test_core_init(struct pcie_epf_device *epf);
static void pcie_epf_test_link_up(struct pcie_epf_device *epf);
static void pcie_epf_test_doorbell(struct pcie_epf_device *epf, uint8_t index);

static const struct pcie_epf_ops g_pcie_epf_test_ops = {
	.unbind = pcie_epf_test_unbind,
	.bind = pcie_epf_test_bind,
};

static const struct pcie_epc_event_ops g_pcie_epf_test_event_ops = {
	.core_init = pcie_epf_test_core_init,
	.link_up = pcie_epf_test_link_up,
	.doorbell = pcie_epf_test_doorbell,
};

static struct pcie_epf_test g_pcie_epf_test[CONFIG_PCIE_EPF_TEST_FUNC_COUNT];

/* Equivalent of the Linux crc32_le(~0, buf, size) used by the host side
 * pci_endpoint_test driver.
 */
static uint32_t pcie_epf_test_crc32(const void *buf, size_t size)
{
	return ~crc32_ieee_update(0, buf, size);
}

/* Use naturally aligned word accesses for the memory mapped EPC window.
 * Byte copies turn each byte into a separate emulated PCI transaction.
 */
static void pcie_epf_test_transfer(void *dst, const void *src, size_t size)
{
	volatile uint8_t *d = dst;
	const volatile uint8_t *s = src;

	if ((((uintptr_t)dst | (uintptr_t)src) & (sizeof(uint64_t) - 1)) == 0) {
		while (size >= sizeof(uint64_t)) {
			*(volatile uint64_t *)d = *(const volatile uint64_t *)s;
			d += sizeof(uint64_t);
			s += sizeof(uint64_t);
			size -= sizeof(uint64_t);
		}
	}
	while (size-- > 0) {
		*d++ = *s++;
	}
}

static void pcie_epf_test_release_bar(struct pcie_epf_test *test, int32_t bar)
{
	struct pcie_epf_device *epf = &test->epf;

	if ((test->programmed_bars & BIT(bar)) != 0U) {
		pcie_epc_clear_bar(epf->epc, epf->funcno, &epf->bar[bar]);
		test->programmed_bars &= ~BIT(bar);
	}
	pcie_epf_free_space(epf, bar, epf->bar[bar].addr);
}

static void pcie_epf_test_release_bars(struct pcie_epf_test *test)
{
	for (int32_t bar = 0; bar < PCIE_CONF_BAR_COUNT; bar++) {
		pcie_epf_test_release_bar(test, bar);
	}
}


static int pcie_epf_test_copy(struct pcie_epf_test *test)
{
	struct pcie_epf_device *epf = &test->epf;
	const struct device *epc = epf->epc;
	struct pcie_epf_test_reg *reg;
	void *vsrc_addr;
	void *vdst_addr;
	uintptr_t src_addr;
	uintptr_t dst_addr;
	int ret;

	reg = epf->bar[test->test_reg_bar].addr;
	vsrc_addr = pcie_epc_mem_alloc_addr(epc, &src_addr, reg->size);
	if (vsrc_addr == NULL) {
		LOG_ERR("Failed to allocate source address");
		reg->status = PCIE_EPF_TEST_STATUS_SRC_ADDR_INVALID;
		return -ENOMEM;
	}

	ret = pcie_epc_map_addr(epc, epf->funcno, src_addr, reg->src_addr, reg->size);
	if (ret < 0) {
		LOG_ERR("Failed to map source address");
		reg->status = PCIE_EPF_TEST_STATUS_SRC_ADDR_INVALID;
		goto err_src_addr;
	}

	vdst_addr = pcie_epc_mem_alloc_addr(epc, &dst_addr, reg->size);
	if (vdst_addr == NULL) {
		LOG_ERR("Failed to allocate destination address");
		reg->status = PCIE_EPF_TEST_STATUS_DST_ADDR_INVALID;
		ret = -ENOMEM;
		goto err_src_map_addr;
	}

	ret = pcie_epc_map_addr(epc, epf->funcno, dst_addr, reg->dst_addr, reg->size);
	if (ret < 0) {
		LOG_ERR("Failed to map destination address");
		reg->status = PCIE_EPF_TEST_STATUS_DST_ADDR_INVALID;
		goto err_dst_addr;
	}

	pcie_epf_test_transfer(vdst_addr, vsrc_addr, reg->size);
	pcie_epc_unmap_addr(epc, epf->funcno, dst_addr);

err_dst_addr:
	pcie_epc_mem_free_addr(epc, dst_addr, reg->size);
err_src_map_addr:
	pcie_epc_unmap_addr(epc, epf->funcno, src_addr);
err_src_addr:
	pcie_epc_mem_free_addr(epc, src_addr, reg->size);
	return ret;
}

static int pcie_epf_test_read(struct pcie_epf_test *test)
{
	struct pcie_epf_device *epf = &test->epf;
	const struct device *epc = epf->epc;
	struct pcie_epf_test_reg *reg;
	void *vsrc_addr;
	uintptr_t src_addr;
	void *buf;
	int ret;

	reg = epf->bar[test->test_reg_bar].addr;
	vsrc_addr = pcie_epc_mem_alloc_addr(epc, &src_addr, reg->size);
	if (vsrc_addr == NULL) {
		LOG_ERR("Failed to allocate address");
		reg->status = PCIE_EPF_TEST_STATUS_SRC_ADDR_INVALID;
		return -ENOMEM;
	}

	ret = pcie_epc_map_addr(epc, epf->funcno, src_addr, reg->src_addr, reg->size);
	if (ret < 0) {
		LOG_ERR("Failed to map address");
		reg->status = PCIE_EPF_TEST_STATUS_SRC_ADDR_INVALID;
		goto err_addr;
	}

	buf = pcie_epc_dma_alloc(epc, reg->size);
	if (buf == NULL) {
		ret = -ENOMEM;
		goto err_map_addr;
	}

	pcie_epf_test_transfer(buf, vsrc_addr, reg->size);
	if (reg->checksum != pcie_epf_test_crc32(buf, reg->size)) {
		ret = -EIO;
	}

	pcie_epc_dma_free(epc, buf);

err_map_addr:
	pcie_epc_unmap_addr(epc, epf->funcno, src_addr);
err_addr:
	pcie_epc_mem_free_addr(epc, src_addr, reg->size);
	return ret;
}

static int pcie_epf_test_write(struct pcie_epf_test *test)
{
	struct pcie_epf_device *epf = &test->epf;
	const struct device *epc = epf->epc;
	struct pcie_epf_test_reg *reg;
	void *vdst_addr;
	uintptr_t dst_addr;
	void *buf;
	int ret;

	reg = epf->bar[test->test_reg_bar].addr;
	vdst_addr = pcie_epc_mem_alloc_addr(epc, &dst_addr, reg->size);
	if (vdst_addr == NULL) {
		LOG_ERR("Failed to allocate address");
		reg->status = PCIE_EPF_TEST_STATUS_DST_ADDR_INVALID;
		return -ENOMEM;
	}

	ret = pcie_epc_map_addr(epc, epf->funcno, dst_addr, reg->dst_addr, reg->size);
	if (ret < 0) {
		LOG_ERR("Failed to map address");
		reg->status = PCIE_EPF_TEST_STATUS_DST_ADDR_INVALID;
		goto err_addr;
	}

	buf = pcie_epc_dma_alloc(epc, reg->size);
	if (buf == NULL) {
		ret = -ENOMEM;
		goto err_map_addr;
	}

	memset(buf, 0xa5, reg->size);
	reg->checksum = pcie_epf_test_crc32(buf, reg->size);
	pcie_epf_test_transfer(vdst_addr, buf, reg->size);
	pcie_epc_dma_free(epc, buf);

err_map_addr:
	pcie_epc_unmap_addr(epc, epf->funcno, dst_addr);
err_addr:
	pcie_epc_mem_free_addr(epc, dst_addr, reg->size);
	return ret;
}

static void pcie_epf_test_raise_irq(struct pcie_epf_test *test, uint8_t irq_type, uint16_t irq)
{
	struct pcie_epf_device *epf = &test->epf;
	const struct device *epc = epf->epc;
	struct pcie_epf_test_reg *reg;

	reg = epf->bar[test->test_reg_bar].addr;
	reg->status |= PCIE_EPF_TEST_STATUS_IRQ_RAISED;

	switch (irq_type) {
	case PCIE_EPF_TEST_IRQ_TYPE_LEGACY:
		pcie_epc_raise_irq(epc, epf->funcno, PCIE_EPC_IRQ_LEGACY, 0);
		break;
	case PCIE_EPF_TEST_IRQ_TYPE_MSI:
		pcie_epc_raise_irq(epc, epf->funcno, PCIE_EPC_IRQ_MSI, irq);
		break;
	case PCIE_EPF_TEST_IRQ_TYPE_MSIX:
		pcie_epc_raise_irq(epc, epf->funcno, PCIE_EPC_IRQ_MSIX, irq);
		break;
	default:
		LOG_ERR("Failed to raise IRQ, unknown type");
		break;
	}
}

static void pcie_epf_test_doorbell(struct pcie_epf_device *epf, uint8_t index)
{
	struct pcie_epf_test *test = CONTAINER_OF(epf, struct pcie_epf_test, epf);

	ARG_UNUSED(index);
	/* Raising the interrupt needs EPC APIs: answer in a thread */
	(void)k_work_submit(&test->doorbell_work);
}

static void pcie_epf_test_doorbell_handler(struct k_work *work)
{
	struct pcie_epf_test *test = CONTAINER_OF(work, struct pcie_epf_test, doorbell_work);
	struct pcie_epf_test_reg *reg = test->epf.bar[test->test_reg_bar].addr;

	reg->status |= PCIE_EPF_TEST_STATUS_DOORBELL_SUCCESS;
	pcie_epf_test_raise_irq(test, reg->irq_type, reg->irq_number);
}

static void pcie_epf_test_doorbell_cleanup(struct pcie_epf_test *test)
{
	struct pcie_epf_test_reg *reg = test->epf.bar[test->test_reg_bar].addr;
	struct k_work_sync sync;

	reg->doorbell_bar = (uint32_t)PCIE_EPF_NO_BAR;
	pcie_epf_free_doorbell(&test->epf);
	k_work_cancel_sync(&test->doorbell_work, &sync);
}

/* Like pci_epf_test_enable_doorbell() of Linux */
static void pcie_epf_test_enable_doorbell(struct pcie_epf_test *test,
					  struct pcie_epf_test_reg *reg)
{
	struct pcie_epf_device *epf = &test->epf;
	const struct pcie_epc_features *features;
	const struct pcie_epf_doorbell_msg *db;
	size_t offset;
	int bar;

	if (pcie_epf_alloc_doorbell(epf, 1) != 0) {
		goto set_status_err;
	}

	db = &epf->db_msg[0];
	test->db_bar_programmed = false;

	if (db->bar != PCIE_EPF_NO_BAR) {
		/* The doorbell target is already exposed via a fixed BAR */
		bar = db->bar;
		offset = db->offset;
	} else {
		features = pcie_epc_get_features(epf->epc, epf->funcno);
		bar = (features != NULL)
			      ? pcie_epc_get_next_free_bar(features, test->test_reg_bar + 1)
			      : -ENOTSUP;
		if (bar < 0) {
			goto err_doorbell_cleanup;
		}

		if (pcie_epf_align_inbound_addr(epf, bar, db->address, &test->db_bar.phys_addr,
						&offset) != 0) {
			goto err_doorbell_cleanup;
		}
	}

	reg->doorbell_data = db->data;
	reg->doorbell_bar = bar;
	reg->doorbell_offset = offset;

	if (db->bar == PCIE_EPF_NO_BAR) {
		test->db_bar.barno = bar;
		test->db_bar.size = epf->bar[bar].size;
		test->db_bar.flags = epf->bar[bar].flags;

		if (pcie_epc_set_bar(epf->epc, epf->funcno, &test->db_bar) != 0) {
			goto err_doorbell_cleanup;
		}

		test->db_bar_programmed = true;
	}

	reg->status |= PCIE_EPF_TEST_STATUS_DOORBELL_ENABLE_SUCCESS;
	return;

err_doorbell_cleanup:
	pcie_epf_test_doorbell_cleanup(test);
set_status_err:
	reg->status |= PCIE_EPF_TEST_STATUS_DOORBELL_ENABLE_FAIL;
}

/* Like pci_epf_test_disable_doorbell() of Linux */
static void pcie_epf_test_disable_doorbell(struct pcie_epf_test *test,
					   struct pcie_epf_test_reg *reg)
{
	struct pcie_epf_device *epf = &test->epf;
	int bar = (int)reg->doorbell_bar;

	if (bar < 0 || bar >= PCIE_CONF_BAR_COUNT) {
		goto set_status_err;
	}

	pcie_epf_test_doorbell_cleanup(test);

	if (test->db_bar_programmed) {
		/* Restore the inbound mapping onto the memory of the BAR */
		if (pcie_epc_set_bar(epf->epc, epf->funcno, &epf->bar[bar]) != 0) {
			goto set_status_err;
		}

		test->db_bar_programmed = false;
	}

	reg->status |= PCIE_EPF_TEST_STATUS_DOORBELL_DISABLE_SUCCESS;
	return;

set_status_err:
	reg->status |= PCIE_EPF_TEST_STATUS_DOORBELL_DISABLE_FAIL;
}

static void pcie_epf_test_cmd_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct pcie_epf_test *test = CONTAINER_OF(dwork, struct pcie_epf_test, work);
	struct pcie_epf_device *epf = &test->epf;
	const struct device *epc = epf->epc;
	struct pcie_epf_test_reg *reg;
	uint32_t command;
	int count;
	int ret;

	reg = epf->bar[test->test_reg_bar].addr;
	command = reg->command;
	if (command == 0U) {
		goto reset_handler;
	}

	reg->command = 0;
	reg->status = 0;

	if (reg->irq_type > PCIE_EPF_TEST_IRQ_TYPE_MSIX) {
		LOG_ERR("Failed to detect IRQ type");
		goto reset_handler;
	}

	if ((command & PCIE_EPF_TEST_COMMAND_RAISE_LEGACY_IRQ) != 0U) {
		reg->status = PCIE_EPF_TEST_STATUS_IRQ_RAISED;
		pcie_epc_raise_irq(epc, epf->funcno, PCIE_EPC_IRQ_LEGACY, 0);
	} else if ((command & PCIE_EPF_TEST_COMMAND_WRITE) != 0U) {
		ret = pcie_epf_test_write(test);
		if (ret < 0) {
			reg->status |= PCIE_EPF_TEST_STATUS_WRITE_FAIL;
		} else {
			reg->status |= PCIE_EPF_TEST_STATUS_WRITE_SUCCESS;
		}

		pcie_epf_test_raise_irq(test, reg->irq_type, reg->irq_number);
	} else if ((command & PCIE_EPF_TEST_COMMAND_READ) != 0U) {
		ret = pcie_epf_test_read(test);
		if (ret < 0) {
			reg->status |= PCIE_EPF_TEST_STATUS_READ_FAIL;
		} else {
			reg->status |= PCIE_EPF_TEST_STATUS_READ_SUCCESS;
		}

		pcie_epf_test_raise_irq(test, reg->irq_type, reg->irq_number);
	} else if ((command & PCIE_EPF_TEST_COMMAND_COPY) != 0U) {
		ret = pcie_epf_test_copy(test);
		if (ret < 0) {
			reg->status |= PCIE_EPF_TEST_STATUS_COPY_FAIL;
		} else {
			reg->status |= PCIE_EPF_TEST_STATUS_COPY_SUCCESS;
		}

		pcie_epf_test_raise_irq(test, reg->irq_type, reg->irq_number);
	} else if ((command & PCIE_EPF_TEST_COMMAND_RAISE_MSI_IRQ) != 0U) {
		count = pcie_epc_get_msi(epc, epf->funcno);
		if (reg->irq_number > count || count <= 0) {
			goto reset_handler;
		}

		reg->status = PCIE_EPF_TEST_STATUS_IRQ_RAISED;
		pcie_epc_raise_irq(epc, epf->funcno, PCIE_EPC_IRQ_MSI, reg->irq_number);
	} else if ((command & PCIE_EPF_TEST_COMMAND_RAISE_MSIX_IRQ) != 0U) {
		count = pcie_epc_get_msix(epc, epf->funcno);
		if (reg->irq_number > count || count <= 0) {
			goto reset_handler;
		}

		reg->status = PCIE_EPF_TEST_STATUS_IRQ_RAISED;
		pcie_epc_raise_irq(epc, epf->funcno, PCIE_EPC_IRQ_MSIX, reg->irq_number);
	} else if ((command & PCIE_EPF_TEST_COMMAND_ENABLE_DOORBELL) != 0U) {
		pcie_epf_test_enable_doorbell(test, reg);
		pcie_epf_test_raise_irq(test, reg->irq_type, reg->irq_number);
	} else if ((command & PCIE_EPF_TEST_COMMAND_DISABLE_DOORBELL) != 0U) {
		pcie_epf_test_disable_doorbell(test, reg);
		pcie_epf_test_raise_irq(test, reg->irq_type, reg->irq_number);
	}

reset_handler:
	k_work_schedule(&test->work, PCIE_EPF_TEST_WORK_PERIOD);
}

static void pcie_epf_test_unbind(struct pcie_epf_device *epf)
{
	struct pcie_epf_test *test = CONTAINER_OF(epf, struct pcie_epf_test, epf);
	struct k_work_sync sync;

	k_work_cancel_sync(&test->core_init_work, &sync);
	k_work_cancel_delayable_sync(&test->work, &sync);
	pcie_epf_free_doorbell(epf);
	k_work_cancel_sync(&test->doorbell_work, &sync);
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
	}
}

/* Like pci_epf_test_set_capabilities() of Linux, for the features Zephyr reports */
static void pcie_epf_test_set_capabilities(struct pcie_epf_test *test,
					   const struct pcie_epc_features *features)
{
	struct pcie_epf_test_reg *reg = test->epf.bar[test->test_reg_bar].addr;
	uint32_t caps = 0;

	if (features != NULL) {
		if (features->msi_capable) {
			caps |= PCIE_EPF_TEST_CAP_MSI;
		}

		if (features->msix_capable) {
			caps |= PCIE_EPF_TEST_CAP_MSIX;
		}

		if (features->dynamic_inbound_mapping) {
			caps |= PCIE_EPF_TEST_CAP_DYNAMIC_INBOUND_MAPPING;
		}

		for (int bar = 0; bar < PCIE_CONF_BAR_COUNT; bar++) {
			if ((features->bar_reserved & BIT(bar)) != 0U) {
				caps |= PCIE_EPF_TEST_CAP_BAR0_RESERVED << bar;
			}
		}
	}

	reg->caps = caps;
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

	pcie_epf_test_set_capabilities(test, features);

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
	if (test_reg_size > (size_t)test->bar_size[test_reg_bar]) {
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

		if (pcie_epf_alloc_space(epf, bar, test->bar_size[bar], features->align) == NULL) {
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

	test->header.interrupt_pin = PCIE_EPF_TEST_INTERRUPT_INTA + epf->funcno;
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
	k_work_init(&test->doorbell_work, pcie_epf_test_doorbell_handler);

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

	for (i = 0; i < CONFIG_PCIE_EPF_TEST_FUNC_COUNT; i++) {
		if (g_pcie_epf_test[i].epf.epc != NULL) {
			ret = -EBUSY;
			goto err;
		}

		pcie_epf_test_init(&g_pcie_epf_test[i]);
		ret = pcie_epc_add_epf(epc, &g_pcie_epf_test[i].epf);
		if (ret < 0) {
			LOG_ERR("func %d bind error", i);
			goto err;
		}
	}

	return 0;

err:
	while (i-- > 0) {
		int err = pcie_epc_remove_epf(epc, &g_pcie_epf_test[i].epf);

		if (err != 0) {
			LOG_ERR("func %d removal failed: %d", i, err);
		}
	}

	return ret;
}

void pcie_epf_test_remove(const struct device *epc)
{
	int i;

	for (i = 0; i < CONFIG_PCIE_EPF_TEST_FUNC_COUNT; i++) {
		int err = pcie_epc_remove_epf(epc, &g_pcie_epf_test[i].epf);

		if (err != 0) {
			LOG_ERR("func %d removal failed: %d", i, err);
		}
	}
}
