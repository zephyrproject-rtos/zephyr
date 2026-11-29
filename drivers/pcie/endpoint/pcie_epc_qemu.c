/*
 * SPDX-FileCopyrightText: Copyright 2020 The Apache Software Foundation
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Ported and modified for Zephyr from Apache NuttX 13.1.0
 * (2b5c0de5e933281c209f954a63b99cf10c132346).
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/drivers/pci/pci_qemu_epc.c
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

#define DT_DRV_COMPAT qemu_pcie_epc

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/pcie/pcie.h>
#include <zephyr/drivers/pcie/endpoint/pcie_epc.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(pcie_qemu_epc, CONFIG_PCIE_EP_LOG_LEVEL);

/* Byte offsets and fields used by the emulated PCI configuration space. */
#define PCI_VENDOR_ID           0x00U
#define PCI_DEVICE_ID           0x02U
#define PCI_REVISION_ID         0x08U
#define PCI_CLASS_PROG          0x09U
#define PCI_CLASS_DEVICE        0x0aU
#define PCI_CACHE_LINE_SIZE     0x0cU
#define PCI_HEADER_TYPE         0x0eU
#define PCI_HEADER_TYPE_NORMAL  0U
#define PCI_SUBSYSTEM_VENDOR_ID 0x2cU
#define PCI_SUBSYSTEM_ID        0x2eU
#define PCI_INTERRUPT_PIN       0x3dU

/* The epc register description */

#define QEMU_EPC_BAR_CTRL    0
#define QEMU_EPC_BAR_PCI_CFG 1
#define QEMU_EPC_BAR_BAR_CFG 2
#define QEMU_EPC_BAR_WINDOW  3

#define QEMU_EPC_CTRL_OFF_START       0x00
#define QEMU_EPC_CTRL_OFF_WIN_START   0x08
#define QEMU_EPC_CTRL_OFF_WIN_SIZE    0x10
#define QEMU_EPC_CTRL_OFF_IRQ_TYPE    0x18
#define QEMU_EPC_CTRL_OFF_IRQ_NUM     0x1c
#define QEMU_EPC_CTRL_OFF_OB_MAP_MASK 0x20
#define QEMU_EPC_CTRL_OFF_OB_IDX      0x24
#define QEMU_EPC_CTRL_OFF_OB_MAP_PHYS 0x28
#define QEMU_EPC_CTRL_OFF_OB_MAP_PCI  0x30
#define QEMU_EPC_CTRL_OFF_OB_MAP_SIZE 0x38

#define QEMU_EPC_BAR_CFG_OFF_MASK      0x00
#define QEMU_EPC_BAR_CFG_OFF_NUMBER    0x01
#define QEMU_EPC_BAR_CFG_OFF_FLAGS     0x02
#define QEMU_EPC_BAR_CFG_OFF_RSV       0x04
#define QEMU_EPC_BAR_CFG_OFF_PHYS_ADDR 0x08
#define QEMU_EPC_BAR_CFG_OFF_SIZE      0x10
#define QEMU_EPC_BAR_CFG_SIZE          0x8000

#define QEMU_EPC_CONFIG_SPACE_SIZE 0x1000
#define QEMU_EPC_MAX_FUNCTIONS     1U
#define QEMU_EPC_MAX_INTX_NUM      3U
#define QEMU_EPC_ALIGN_PAGE_SIZE   0x1000

#define QEMU_EPC_NUM_OB_WINDOWS 32

struct qemu_epc {
	/* Must stay first, the device data starts with the EPC control */
	struct pcie_epc_ctrl epc;
	mm_reg_t ctl_base;
	mm_reg_t cfg_base;
	mm_reg_t bar_base;
	uintptr_t ob_phys[QEMU_EPC_NUM_OB_WINDOWS];
	struct pcie_epc_mem mem;
};

BUILD_ASSERT(offsetof(struct qemu_epc, epc) == 0,
	     "the EPC control structure must be the first member");

K_HEAP_DEFINE(g_qemu_epc_dmaheap, CONFIG_PCIE_EPC_QEMU_DMA_HEAP_SIZE);

SYS_BITARRAY_DEFINE_STATIC(g_qemu_epc_ob_bitmap, (size_t)CONFIG_PCIE_EPC_QEMU_WINDOW_PAGES);

static const struct pcie_epc_features g_qemu_epc_features = {
	.linkup_notifier = false,
	.core_init_notifier = false,
	.msi_capable = false,
	.msix_capable = false,
};

struct qemu_epc_config {
	/* Must stay first, the device config starts with the EPC config */
	struct pcie_epc_config epc;
	struct pcie_dev *pcie;
};

BUILD_ASSERT(offsetof(struct qemu_epc_config, epc) == 0, "the EPC config must be the first member");

static void qemu_epc_ctl_write8(struct qemu_epc *qep, unsigned int offset, uint8_t value)
{
	sys_write8(value, qep->ctl_base + offset);
}

static void qemu_epc_ctl_write32(struct qemu_epc *qep, unsigned int offset, uint32_t value)
{
	sys_write32(value, qep->ctl_base + offset);
}

static void qemu_epc_ctl_write64(struct qemu_epc *qep, unsigned int offset, uint64_t value)
{
	sys_write64(value, qep->ctl_base + offset);
}

static uint32_t qemu_epc_ctl_read32(struct qemu_epc *qep, unsigned int offset)
{
	return sys_read32(qep->ctl_base + offset);
}

static uint64_t qemu_epc_ctl_read64(struct qemu_epc *qep, unsigned int offset)
{
	return sys_read64(qep->ctl_base + offset);
}

static void qemu_epc_cfg_write8(struct qemu_epc *qep, unsigned int offset, uint8_t value)
{
	sys_write8(value, qep->cfg_base + offset);
}

static void qemu_epc_cfg_write16(struct qemu_epc *qep, unsigned int offset, uint16_t value)
{
	sys_write16(value, qep->cfg_base + offset);
}

static uint8_t qemu_epc_bar_cfg_read8(struct qemu_epc *qep, unsigned int offset)
{
	return sys_read8(qep->bar_base + offset);
}

static void qemu_epc_bar_cfg_write8(struct qemu_epc *qep, unsigned int offset, uint8_t value)
{
	sys_write8(value, qep->bar_base + offset);
}

static void qemu_epc_bar_cfg_write64(struct qemu_epc *qep, unsigned int offset, uint64_t value)
{
	sys_write64(value, qep->bar_base + offset);
}

static uint32_t qemu_epc_func_base(struct qemu_epc *qep, uint8_t funcno)
{
	ARG_UNUSED(qep);

	return QEMU_EPC_CONFIG_SPACE_SIZE * funcno;
}

static int qemu_epc_write_header(const struct device *dev, uint8_t funcno,
				 struct pcie_epf_header *hdr)
{
	struct qemu_epc *qep = dev->data;
	uint32_t base;

	base = qemu_epc_func_base(qep, funcno);
	qemu_epc_cfg_write16(qep, base + PCI_VENDOR_ID, hdr->vendorid);
	qemu_epc_cfg_write16(qep, base + PCI_DEVICE_ID, hdr->deviceid);
	qemu_epc_cfg_write8(qep, base + PCI_REVISION_ID, hdr->revid);
	qemu_epc_cfg_write8(qep, base + PCI_CLASS_PROG, hdr->progif_code);
	qemu_epc_cfg_write8(qep, base + PCI_HEADER_TYPE, PCI_HEADER_TYPE_NORMAL);
	qemu_epc_cfg_write8(qep, base + PCI_CLASS_DEVICE, hdr->subclass_code);
	qemu_epc_cfg_write8(qep, base + PCI_CLASS_DEVICE + 1U, hdr->baseclass_code);
	qemu_epc_cfg_write8(qep, base + PCI_CACHE_LINE_SIZE, hdr->cache_line_size);
	qemu_epc_cfg_write16(qep, base + PCI_SUBSYSTEM_VENDOR_ID, hdr->subsys_vendor_id);
	qemu_epc_cfg_write16(qep, base + PCI_SUBSYSTEM_ID, hdr->subsys_id);
	qemu_epc_cfg_write8(qep, base + PCI_INTERRUPT_PIN, hdr->interrupt_pin);

	return 0;
}

static int qemu_epc_set_bar(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar)
{
	struct qemu_epc *qep = dev->data;
	uint32_t base;
	uint8_t mask;

	/* The QEMU bridge registers only 32-bit memory BARs. */
	if (PCIE_CONF_BAR_IO(bar->flags) || PCIE_CONF_BAR_64(bar->flags) ||
	    PCIE_CONF_BAR_INVAL_FLAGS(bar->flags)) {
		return -ENOTSUP;
	}

	base = qemu_epc_func_base(qep, funcno);
	qemu_epc_bar_cfg_write8(qep, base + QEMU_EPC_BAR_CFG_OFF_NUMBER, bar->barno);
	qemu_epc_bar_cfg_write64(qep, base + QEMU_EPC_BAR_CFG_OFF_PHYS_ADDR, bar->phys_addr);
	qemu_epc_bar_cfg_write64(qep, base + QEMU_EPC_BAR_CFG_OFF_SIZE, bar->size);
	qemu_epc_bar_cfg_write8(qep, base + QEMU_EPC_BAR_CFG_OFF_FLAGS, bar->flags);
	mask = qemu_epc_bar_cfg_read8(qep, base + QEMU_EPC_BAR_CFG_OFF_MASK) | BIT(bar->barno);
	qemu_epc_bar_cfg_write8(qep, base + QEMU_EPC_BAR_CFG_OFF_MASK, mask);

	return 0;
}

static void qemu_epc_clear_bar(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar)
{
	struct qemu_epc *qep = dev->data;
	uint32_t base;
	uint8_t mask;

	base = qemu_epc_func_base(qep, funcno);
	qemu_epc_bar_cfg_write8(qep, base + QEMU_EPC_BAR_CFG_OFF_NUMBER, bar->barno);
	qemu_epc_bar_cfg_write64(qep, base + QEMU_EPC_BAR_CFG_OFF_SIZE, 0U);
	qemu_epc_bar_cfg_write64(qep, base + QEMU_EPC_BAR_CFG_OFF_PHYS_ADDR, 0U);
	mask = qemu_epc_bar_cfg_read8(qep, base + QEMU_EPC_BAR_CFG_OFF_MASK) & ~BIT(bar->barno);
	qemu_epc_bar_cfg_write8(qep, base + QEMU_EPC_BAR_CFG_OFF_MASK, mask);
}

static int qemu_epc_map_addr(const struct device *dev, uint8_t funcno, uintptr_t addr,
			     uint64_t pci_addr, size_t size)
{
	struct qemu_epc *qep = dev->data;
	uint32_t base;
	uint32_t mask;
	uint32_t idx;

	base = qemu_epc_func_base(qep, funcno);
	mask = qemu_epc_ctl_read32(qep, base + QEMU_EPC_CTRL_OFF_OB_MAP_MASK);
	if (mask == UINT32_MAX) {
		return -ENOMEM;
	}

	idx = find_lsb_set(~mask) - 1U;

	qemu_epc_ctl_write32(qep, base + QEMU_EPC_CTRL_OFF_OB_IDX, idx);
	qemu_epc_ctl_write64(qep, base + QEMU_EPC_CTRL_OFF_OB_MAP_PHYS, addr);
	qemu_epc_ctl_write64(qep, base + QEMU_EPC_CTRL_OFF_OB_MAP_PCI, pci_addr);
	qemu_epc_ctl_write64(qep, base + QEMU_EPC_CTRL_OFF_OB_MAP_SIZE, size);
	qemu_epc_ctl_write32(qep, base + QEMU_EPC_CTRL_OFF_OB_MAP_MASK, mask | BIT(idx));
	qep->ob_phys[idx] = addr;

	return 0;
}

static void qemu_epc_unmap_addr(const struct device *dev, uint8_t funcno, uintptr_t addr)
{
	struct qemu_epc *qep = dev->data;
	uint32_t base;
	uint32_t mask;
	int i;

	base = qemu_epc_func_base(qep, funcno);
	mask = qemu_epc_ctl_read32(qep, base + QEMU_EPC_CTRL_OFF_OB_MAP_MASK);
	for (i = 0; i < QEMU_EPC_NUM_OB_WINDOWS; i++) {
		if ((mask & BIT(i)) != 0U && qep->ob_phys[i] == addr) {
			/* The bridge looks up ranges independently of the slot mask. */
			qemu_epc_ctl_write32(qep, base + QEMU_EPC_CTRL_OFF_OB_IDX, i);
			qemu_epc_ctl_write64(qep, base + QEMU_EPC_CTRL_OFF_OB_MAP_SIZE, 0U);
			mask &= ~BIT(i);
			qemu_epc_ctl_write32(qep, base + QEMU_EPC_CTRL_OFF_OB_MAP_MASK, mask);
			break;
		}
	}
}

static int qemu_epc_raise_irq(const struct device *dev, uint8_t funcno, enum pcie_epc_irq_type type,
			      uint16_t interrupt_num)
{
	struct qemu_epc *qep = dev->data;
	uint32_t base;

	base = qemu_epc_func_base(qep, funcno);
	switch (type) {
	case PCIE_EPC_IRQ_LEGACY:
		/* The bridge numbers INTA through INTD from zero. */
		if (interrupt_num > QEMU_EPC_MAX_INTX_NUM) {
			return -EINVAL;
		}

		qemu_epc_ctl_write32(qep, base + QEMU_EPC_CTRL_OFF_IRQ_TYPE, type);
		qemu_epc_ctl_write32(qep, base + QEMU_EPC_CTRL_OFF_IRQ_NUM, interrupt_num);
		return 0;
	case PCIE_EPC_IRQ_MSI:
	case PCIE_EPC_IRQ_MSIX:
		return -ENOTSUP;
	default:
		LOG_ERR("Failed to raise IRQ, unknown type");
		return -EINVAL;
	}
}

static int qemu_epc_start(const struct device *dev)
{
	struct qemu_epc *qep = dev->data;

	qemu_epc_ctl_write8(qep, QEMU_EPC_CTRL_OFF_START, 1);
	return 0;
}

static const struct pcie_epc_features *qemu_epc_get_features(const struct device *dev,
							     uint8_t funcno)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(funcno);
	return &g_qemu_epc_features;
}

static DEVICE_API(pcie_epc, qemu_epc_api) = {
	.write_header = qemu_epc_write_header,
	.set_bar = qemu_epc_set_bar,
	.clear_bar = qemu_epc_clear_bar,
	.map_addr = qemu_epc_map_addr,
	.unmap_addr = qemu_epc_unmap_addr,
	.raise_irq = qemu_epc_raise_irq,
	.start = qemu_epc_start,
	.get_features = qemu_epc_get_features,
};

static int qemu_epc_map_bar(pcie_bdf_t bdf, uint8_t barno, mm_reg_t *base, size_t *size)
{
	struct pcie_bar mbar;

	if (!pcie_get_mbar(bdf, barno, &mbar)) {
		return -ENODEV;
	}

	device_map(base, mbar.phys_addr, mbar.size, K_MEM_CACHE_NONE);
	*size = mbar.size;

	return 0;
}

static int qemu_epc_init(const struct device *dev)
{
	const struct qemu_epc_config *cfg = dev->config;
	struct qemu_epc *qep = dev->data;
	struct pcie_bar window;
	uint64_t win_pages;
	uint64_t phys;
	mm_reg_t virt;
	size_t cfg_size;
	size_t bar_size;
	size_t ctl_size;
	size_t size;
	int ret;

	if (cfg->pcie->bdf == PCIE_BDF_NONE) {
		LOG_ERR("QEMU EPC device not found");
		return -ENODEV;
	}

	pcie_set_cmd(cfg->pcie->bdf, PCIE_CONF_CMDSTAT_MASTER, false);
	pcie_set_cmd(cfg->pcie->bdf, PCIE_CONF_CMDSTAT_MEM, true);

	ret = qemu_epc_map_bar(cfg->pcie->bdf, QEMU_EPC_BAR_PCI_CFG, &qep->cfg_base, &cfg_size);
	if (ret != 0) {
		LOG_ERR("Cannot map device registers");
		return ret;
	}

	ret = qemu_epc_map_bar(cfg->pcie->bdf, QEMU_EPC_BAR_BAR_CFG, &qep->bar_base, &bar_size);
	if (ret != 0) {
		LOG_ERR("Cannot map device register for bar");
		goto unmap_cfg;
	}

	ret = qemu_epc_map_bar(cfg->pcie->bdf, QEMU_EPC_BAR_CTRL, &qep->ctl_base, &ctl_size);
	if (ret != 0) {
		LOG_ERR("Cannot map ctrl register");
		goto unmap_bar;
	}

	phys = qemu_epc_ctl_read64(qep, QEMU_EPC_CTRL_OFF_WIN_START);
	/* The backing bitmap is statically sized, clamp the usable part of
	 * the window accordingly.
	 */
	win_pages = qemu_epc_ctl_read64(qep, QEMU_EPC_CTRL_OFF_WIN_SIZE) / QEMU_EPC_ALIGN_PAGE_SIZE;
	win_pages = MIN(win_pages, CONFIG_PCIE_EPC_QEMU_WINDOW_PAGES);
	size = win_pages * QEMU_EPC_ALIGN_PAGE_SIZE;

	if (!pcie_get_mbar(cfg->pcie->bdf, QEMU_EPC_BAR_WINDOW, &window)) {
		LOG_ERR("Outbound window memory BAR not found");
		ret = -ENODEV;
		goto unmap_ctl;
	}

	if (win_pages == 0U || win_pages > SIZE_MAX / QEMU_EPC_ALIGN_PAGE_SIZE) {
		LOG_ERR("Outbound window must contain at least one page and fit in size_t");
		ret = -EINVAL;
		goto unmap_ctl;
	}

	if (phys != window.phys_addr || size > window.size) {
		LOG_ERR("Outbound window must start at the BAR base and fit within the BAR");
		ret = -EINVAL;
		goto unmap_ctl;
	}

	if (!IS_ALIGNED(phys, QEMU_EPC_ALIGN_PAGE_SIZE)) {
		LOG_ERR("Outbound window base is not page-aligned");
		ret = -EINVAL;
		goto unmap_ctl;
	}

	if (phys > UINTPTR_MAX - (size - 1U)) {
		LOG_ERR("Outbound window address range exceeds UINTPTR_MAX");
		ret = -EINVAL;
		goto unmap_ctl;
	}

	ret = pcie_epc_init(dev, &g_qemu_epc_dmaheap);
	if (ret != 0) {
		LOG_ERR("Failed to initialize the EPC control");
		goto unmap_ctl;
	}

	device_map(&virt, phys, size, K_MEM_CACHE_NONE);

	qep->mem = (struct pcie_epc_mem){
		.virt_base = (void *)virt,
		.phys_base = phys,
		.size = size,
		.page_size = QEMU_EPC_ALIGN_PAGE_SIZE,
		.bitmap = &g_qemu_epc_ob_bitmap,
	};

	ret = pcie_epc_mem_multi_init(dev, &qep->mem, 1);
	if (ret != 0) {
		LOG_ERR("epc mem init error");
		goto unmap_window;
	}

	pcie_set_cmd(cfg->pcie->bdf, PCIE_CONF_CMDSTAT_MASTER, true);

	return 0;

unmap_window:
	device_unmap(virt, size);
unmap_ctl:
	device_unmap(qep->ctl_base, ctl_size);
unmap_bar:
	device_unmap(qep->bar_base, bar_size);
unmap_cfg:
	device_unmap(qep->cfg_base, cfg_size);
	return ret;
}

#define QEMU_EPC_DEVICE_INIT(n)                                                                    \
	BUILD_ASSERT((n) == 0, "only one QEMU EPC instance is supported");                         \
	BUILD_ASSERT(DT_INST_PROP(n, max_functions) <= QEMU_EPC_MAX_FUNCTIONS,                     \
		     "too many functions for the QEMU EPC");                                       \
	DEVICE_PCIE_INST_DECLARE(n);                                                               \
	static struct qemu_epc qemu_epc_data_##n;                                                  \
	static const struct qemu_epc_config qemu_epc_config_##n = {                                \
		DEVICE_PCIE_INST_INIT(n, pcie),                                                    \
		.epc =                                                                             \
			{                                                                          \
				.max_functions = DT_INST_PROP(n, max_functions),                   \
			},                                                                         \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, qemu_epc_init, NULL, &qemu_epc_data_##n, &qemu_epc_config_##n,    \
			      POST_KERNEL, CONFIG_PCIE_EPC_INIT_PRIORITY, &qemu_epc_api);

DT_INST_FOREACH_STATUS_OKAY(QEMU_EPC_DEVICE_INIT)
