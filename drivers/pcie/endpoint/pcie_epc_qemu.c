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
 * https://github.com/apache/nuttx/blob/nuttx-13.1.0/drivers/pci/pci_qemu_epc.c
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
#define PCI_VENDOR_ID             0x00U
#define PCI_DEVICE_ID             0x02U
#define PCI_STATUS                0x06U
#define PCI_STATUS_CAP_LIST       0x0010U
#define PCI_REVISION_ID           0x08U
#define PCI_CLASS_PROG            0x09U
#define PCI_CLASS_DEVICE          0x0aU
#define PCI_CACHE_LINE_SIZE       0x0cU
#define PCI_HEADER_TYPE           0x0eU
#define PCI_HEADER_TYPE_NORMAL    0U
#define PCI_SUBSYSTEM_VENDOR_ID   0x2cU
#define PCI_SUBSYSTEM_ID          0x2eU
#define PCI_CAPABILITY_LIST       0x34U
#define PCI_INTERRUPT_PIN         0x3dU
#define PCI_CAP_LIST_NEXT         1U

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
#define QEMU_EPC_CTRL_OFF_DB_CTRL     0x40
#define QEMU_EPC_CTRL_OFF_DB_OFFSET   0x44
#define QEMU_EPC_CTRL_OFF_DB_SIZE     0x48
#define QEMU_EPC_CTRL_OFF_DB_STATUS   0x4c

#define QEMU_EPC_DB_CTRL_ENABLE     BIT(31)
#define QEMU_EPC_DB_CTRL_ACCESS_IRQ BIT(30)
#define QEMU_EPC_DB_STATUS_PENDING  BIT(0)
#define QEMU_EPC_DB_STATUS_ACCESS   BIT(1)

/* The device model has the BARs, and so the doorbell, of one function */
#define QEMU_EPC_DB_FUNCNO 0U

#define QEMU_EPC_BAR_CFG_OFF_MASK      0x00
#define QEMU_EPC_BAR_CFG_OFF_NUMBER    0x01
#define QEMU_EPC_BAR_CFG_OFF_FLAGS     0x02
#define QEMU_EPC_BAR_CFG_OFF_RSV       0x04
#define QEMU_EPC_BAR_CFG_OFF_PHYS_ADDR 0x08
#define QEMU_EPC_BAR_CFG_OFF_SIZE      0x10
#define QEMU_EPC_BAR_CFG_SIZE          0x8000

/* Conventional PCI capability storage. */
#define QEMU_EPC_CAP_AREA_START 0x80U
#define QEMU_EPC_CAP_AREA_END   0x100U

#define QEMU_EPC_CONFIG_SPACE_SIZE 0x1000
#define QEMU_EPC_MAX_FUNCTIONS     1U
#define QEMU_EPC_ALIGN_PAGE_SIZE   0x1000

#define QEMU_EPC_NUM_OB_WINDOWS 32

/* ABI version of the device model, EPC1 when it can stop the link */
#define QEMU_EPC_ACCESS_ABI      0x50U
#define QEMU_EPC_ACCESS_ABI_EPC1 0x45504331U

/* Software BAR access mailbox of the EPC1 device model */
#define QEMU_EPC_ACCESS_MASK     0x54U
#define QEMU_EPC_ACCESS_INFO     0x58U
#define QEMU_EPC_ACCESS_OFFSET   0x5cU
#define QEMU_EPC_ACCESS_DATA     0x60U
#define QEMU_EPC_ACCESS_FEATURES 0x68U
#define QEMU_EPC_INTX_LEVEL      0x6cU
#define QEMU_EPC_ACCESS_ID       0x70U
#define QEMU_EPC_ACCESS_DONE     0x74U
#define QEMU_EPC_ACCESS_ERROR    0x78U

#define QEMU_EPC_ACCESS_INFO_PENDING  BIT(31)
#define QEMU_EPC_ACCESS_INFO_WRITE    BIT(30)
#define QEMU_EPC_ACCESS_INFO_BAR(info)  (((info) >> 16) & 0x7U)
#define QEMU_EPC_ACCESS_INFO_SIZE(info) ((info) & 0xffU)
#define QEMU_EPC_ACCESS_FEATURE_IRQ   BIT(0)

struct qemu_epc_caps_s {
	/* Offset the next capability is placed at, 0 when none was added */
	uint8_t next;
	/* Offset of the last capability, 0 when none was added */
	uint8_t tail;
};

struct qemu_epc_s {
	/* Must stay first, the device data starts with the EPC control */
	struct pcie_epc_ctrl epc;
	struct qemu_epc_caps_s caps[QEMU_EPC_MAX_FUNCTIONS];
	struct pcie_dev *pdev;
	mm_reg_t ctl_base;
	mm_reg_t cfg_base;
	mm_reg_t bar_base;
	uintptr_t ob_phys[QEMU_EPC_NUM_OB_WINDOWS];
	struct pcie_epc_mem mem;
	struct pcie_epc_features features;
	/* The device model implements the EPC1 ABI, which can stop the link and
	 * deliver the host accesses to a BAR
	 */
	bool epc1;
};

BUILD_ASSERT(offsetof(struct qemu_epc_s, epc) == 0,
	     "the EPC control structure must be the first member");

K_HEAP_DEFINE(g_qemu_epc_dmaheap, CONFIG_PCIE_EPC_QEMU_DMA_HEAP_SIZE);

SYS_BITARRAY_DEFINE_STATIC(g_qemu_epc_ob_bitmap, (size_t)CONFIG_PCIE_EPC_QEMU_WINDOW_PAGES);

static const struct pcie_epc_features g_qemu_epc_features = {
	.linkup_notifier = false,
	.core_init_notifier = false,
	.msi_capable = false,
	.msix_capable = false,
	.capability_writable = true,
	/* The device model reads the BAR address at each host access */
	.dynamic_inbound_mapping = true,
};

struct qemu_epc_config_s {
	/* Must stay first, the device config starts with the EPC config */
	struct pcie_epc_config epc;
	struct pcie_dev *pcie;
	/* The devicetree node has an interrupt */
	bool has_irq;
	/* The BAR range that raises the doorbell, valid with has_doorbell */
	bool has_doorbell;
	uint8_t doorbell_bar;
	uint8_t doorbell_width;
	uint32_t doorbell_offset;
	unsigned int irq_priority;
	uint32_t irq_flags;
};

BUILD_ASSERT(offsetof(struct qemu_epc_config_s, epc) == 0,
	     "the EPC config must be the first member");

static void qemu_epc_ctl_write8(struct qemu_epc_s *qep, unsigned int offset, uint8_t value)
{
	sys_write8(value, qep->ctl_base + offset);
}

static void qemu_epc_ctl_write32(struct qemu_epc_s *qep, unsigned int offset, uint32_t value)
{
	sys_write32(value, qep->ctl_base + offset);
}

static void qemu_epc_ctl_write64(struct qemu_epc_s *qep, unsigned int offset, uint64_t value)
{
	sys_write64(value, qep->ctl_base + offset);
}

static uint32_t qemu_epc_ctl_read32(struct qemu_epc_s *qep, unsigned int offset)
{
	return sys_read32(qep->ctl_base + offset);
}

static uint64_t qemu_epc_ctl_read64(struct qemu_epc_s *qep, unsigned int offset)
{
	return sys_read64(qep->ctl_base + offset);
}

static uint16_t qemu_epc_cfg_read16(struct qemu_epc_s *qep, unsigned int offset)
{
	return sys_read16(qep->cfg_base + offset);
}

static void qemu_epc_cfg_write8(struct qemu_epc_s *qep, unsigned int offset, uint8_t value)
{
	sys_write8(value, qep->cfg_base + offset);
}

static void qemu_epc_cfg_write16(struct qemu_epc_s *qep, unsigned int offset, uint16_t value)
{
	sys_write16(value, qep->cfg_base + offset);
}

static uint8_t qemu_epc_bar_cfg_read8(struct qemu_epc_s *qep, unsigned int offset)
{
	return sys_read8(qep->bar_base + offset);
}

static void qemu_epc_bar_cfg_write8(struct qemu_epc_s *qep, unsigned int offset, uint8_t value)
{
	sys_write8(value, qep->bar_base + offset);
}

static void qemu_epc_bar_cfg_write64(struct qemu_epc_s *qep, unsigned int offset, uint64_t value)
{
	sys_write64(value, qep->bar_base + offset);
}

static uint32_t qemu_epc_func_base(struct qemu_epc_s *qep, uint8_t funcno)
{
	ARG_UNUSED(qep);

	return QEMU_EPC_CONFIG_SPACE_SIZE * funcno;
}

static int qemu_epc_write_header(const struct device *dev, uint8_t funcno,
				 struct pcie_epf_header *hdr)
{
	struct qemu_epc_s *qep = dev->data;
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

static int qemu_epc_add_capability(const struct device *dev, uint8_t funcno, uint8_t id,
				   const void *body, size_t len)
{
	struct qemu_epc_s *qep = dev->data;
	struct qemu_epc_caps_s *caps = &qep->caps[funcno];
	const uint8_t *bytes = body;
	/* The capability is dword aligned and starts with its ID and link */
	const size_t size = ROUND_UP(len + 2U, 4U);
	uint32_t base = qemu_epc_func_base(qep, funcno);
	uint8_t off = (caps->next != 0U) ? caps->next : QEMU_EPC_CAP_AREA_START;
	uint16_t status;

	if (size > QEMU_EPC_CAP_AREA_END - off) {
		return -ENOSPC;
	}

	for (size_t i = 0; i < size; i++) {
		/* The first two bytes link the capability, the tail is padding */
		uint8_t val = (i >= 2U && i - 2U < len) ? bytes[i - 2U] : 0U;

		qemu_epc_cfg_write8(qep, base + off + i, (i == 0U) ? id : val);
	}

	/* Link the capability once it is complete */
	if (caps->tail == 0U) {
		qemu_epc_cfg_write8(qep, base + PCI_CAPABILITY_LIST, off);
		status = qemu_epc_cfg_read16(qep, base + PCI_STATUS);
		qemu_epc_cfg_write16(qep, base + PCI_STATUS, status | PCI_STATUS_CAP_LIST);
	} else {
		qemu_epc_cfg_write8(qep, base + caps->tail + PCI_CAP_LIST_NEXT, off);
	}

	caps->tail = off;
	caps->next = off + size;

	return 0;
}

static void qemu_epc_clear_capabilities(const struct device *dev, uint8_t funcno)
{
	struct qemu_epc_s *qep = dev->data;
	struct qemu_epc_caps_s *caps = &qep->caps[funcno];
	uint32_t base = qemu_epc_func_base(qep, funcno);
	uint16_t status;

	if (caps->tail == 0U) {
		return;
	}

	for (uint32_t off = QEMU_EPC_CAP_AREA_START; off < caps->next; off++) {
		qemu_epc_cfg_write8(qep, base + off, 0U);
	}

	qemu_epc_cfg_write8(qep, base + PCI_CAPABILITY_LIST, 0U);
	status = qemu_epc_cfg_read16(qep, base + PCI_STATUS);
	qemu_epc_cfg_write16(qep, base + PCI_STATUS, status & ~PCI_STATUS_CAP_LIST);
	caps->next = 0U;
	caps->tail = 0U;
}

static int qemu_epc_set_bar(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar)
{
	struct qemu_epc_s *qep = dev->data;
	uint32_t base;
	uint8_t mask;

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
	struct qemu_epc_s *qep = dev->data;
	uint32_t base;
	uint8_t mask;

	base = qemu_epc_func_base(qep, funcno);
	mask = qemu_epc_bar_cfg_read8(qep, base + QEMU_EPC_BAR_CFG_OFF_MASK) & ~BIT(bar->barno);
	qemu_epc_bar_cfg_write8(qep, base + QEMU_EPC_BAR_CFG_OFF_MASK, mask);
}

static int qemu_epc_map_addr(const struct device *dev, uint8_t funcno, uintptr_t addr,
			     uint64_t pci_addr, size_t size)
{
	struct qemu_epc_s *qep = dev->data;
	uint32_t idx = 0;
	uint32_t base;
	uint32_t mask;

	base = qemu_epc_func_base(qep, funcno);
	mask = qemu_epc_ctl_read32(qep, base + QEMU_EPC_CTRL_OFF_OB_MAP_MASK);
	while ((mask & BIT(idx)) != 0U) {
		if (++idx >= QEMU_EPC_NUM_OB_WINDOWS) {
			return -ENOMEM;
		}
	}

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
	struct qemu_epc_s *qep = dev->data;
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
	struct qemu_epc_s *qep = dev->data;
	uint32_t base;

	base = qemu_epc_func_base(qep, funcno);
	switch (type) {
	case PCIE_EPC_IRQ_LEGACY:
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
	struct qemu_epc_s *qep = dev->data;

	qemu_epc_ctl_write8(qep, QEMU_EPC_CTRL_OFF_START, 1);
	return 0;
}

static const struct pcie_epc_features *qemu_epc_get_features(const struct device *dev,
							     uint8_t funcno)
{
	struct qemu_epc_s *qep = dev->data;

	ARG_UNUSED(funcno);
	return &qep->features;
}

static int qemu_epc_bar_access_enable(const struct device *dev, uint8_t funcno, uint8_t bar,
				      bool enable)
{
	struct qemu_epc_s *qep = dev->data;
	uint32_t mask;

	if (!qep->epc1) {
		return -ENOTSUP;
	}

	mask = qemu_epc_ctl_read32(qep, QEMU_EPC_ACCESS_MASK);
	mask = enable ? (mask | BIT(bar)) : (mask & ~BIT(bar));
	qemu_epc_ctl_write32(qep, QEMU_EPC_ACCESS_MASK, mask);
	return 0;
}

static int qemu_epc_bar_access_get(const struct device *dev, uint8_t funcno,
				   struct pcie_epc_bar_access *access)
{
	struct qemu_epc_s *qep = dev->data;
	uint32_t info;

	if (!qep->epc1) {
		return -ENOTSUP;
	}

	access->id = qemu_epc_ctl_read32(qep, QEMU_EPC_ACCESS_ID);
	info = qemu_epc_ctl_read32(qep, QEMU_EPC_ACCESS_INFO);
	if ((info & QEMU_EPC_ACCESS_INFO_PENDING) == 0U) {
		return -EAGAIN;
	}

	access->offset = qemu_epc_ctl_read32(qep, QEMU_EPC_ACCESS_OFFSET);
	access->value = qemu_epc_ctl_read64(qep, QEMU_EPC_ACCESS_DATA);
	access->bar = QEMU_EPC_ACCESS_INFO_BAR(info);
	access->size = QEMU_EPC_ACCESS_INFO_SIZE(info);
	access->write = (info & QEMU_EPC_ACCESS_INFO_WRITE) != 0U;

	/* A new access may have replaced the one read above */
	if (qemu_epc_ctl_read32(qep, QEMU_EPC_ACCESS_ID) != access->id ||
	    qemu_epc_ctl_read32(qep, QEMU_EPC_ACCESS_INFO) != info) {
		return -EAGAIN;
	}

	return 0;
}

static int qemu_epc_bar_access_complete(const struct device *dev, uint8_t funcno,
					const struct pcie_epc_bar_access *access, int status)
{
	struct qemu_epc_s *qep = dev->data;

	if (!qep->epc1) {
		return -ENOTSUP;
	}

	if (qemu_epc_ctl_read32(qep, QEMU_EPC_ACCESS_ID) != access->id ||
	    (qemu_epc_ctl_read32(qep, QEMU_EPC_ACCESS_INFO) & QEMU_EPC_ACCESS_INFO_PENDING) == 0U) {
		return -ESTALE;
	}

	qemu_epc_ctl_write64(qep, QEMU_EPC_ACCESS_DATA, access->value);
	qemu_epc_ctl_write32(qep, QEMU_EPC_ACCESS_ERROR, status != 0);
	qemu_epc_ctl_write32(qep, QEMU_EPC_ACCESS_DONE, access->id);
	return 0;
}

static int qemu_epc_set_legacy_irq(const struct device *dev, uint8_t funcno, bool asserted)
{
	struct qemu_epc_s *qep = dev->data;

	if (!qep->epc1) {
		return -ENOTSUP;
	}

	qemu_epc_ctl_write32(qep, QEMU_EPC_INTX_LEVEL, asserted);
	return 0;
}

static int qemu_epc_stop(const struct device *dev)
{
	struct qemu_epc_s *qep = dev->data;

	if (!qep->epc1) {
		return -ENOTSUP;
	}
	qemu_epc_ctl_write8(qep, QEMU_EPC_CTRL_OFF_START, 0);
	qemu_epc_ctl_write32(qep, QEMU_EPC_INTX_LEVEL, 0U);
	return 0;
}

/*
 * The doorbell range lies in a BAR of the function, which the device model
 * watches for host writes: report it as a doorbell already exposed in that
 * BAR. The range has no address on the bus of the endpoint, and any value
 * written to it rings the doorbell.
 */
static int qemu_epc_get_aux_resources_count(const struct device *dev, uint8_t funcno)
{
	const struct qemu_epc_config_s *cfg = dev->config;

	return (cfg->has_doorbell && funcno == QEMU_EPC_DB_FUNCNO) ? 1 : 0;
}

static int qemu_epc_get_aux_resources(const struct device *dev, uint8_t funcno,
				      struct pcie_epc_aux_resource *resources, int num_resources)
{
	const struct qemu_epc_config_s *cfg = dev->config;

	if (num_resources < qemu_epc_get_aux_resources_count(dev, funcno)) {
		return -EINVAL;
	}

	if (!cfg->has_doorbell || funcno != QEMU_EPC_DB_FUNCNO) {
		return 0;
	}

	resources[0] = (struct pcie_epc_aux_resource){
		.type = PCIE_EPC_AUX_DOORBELL_MMIO,
		.phys_addr = 0,
		.size = cfg->doorbell_width,
		.bar = cfg->doorbell_bar,
		.bar_offset = cfg->doorbell_offset,
		.u.db_mmio.data = 0,
	};

	return 0;
}

static DEVICE_API(pcie_epc, qemu_epc_api) = {
	.write_header = qemu_epc_write_header,
	.add_capability = qemu_epc_add_capability,
	.clear_capabilities = qemu_epc_clear_capabilities,
	.set_bar = qemu_epc_set_bar,
	.clear_bar = qemu_epc_clear_bar,
	.map_addr = qemu_epc_map_addr,
	.unmap_addr = qemu_epc_unmap_addr,
	.raise_irq = qemu_epc_raise_irq,
	.start = qemu_epc_start,
	.stop = qemu_epc_stop,
	.get_features = qemu_epc_get_features,
	.get_aux_resources_count = qemu_epc_get_aux_resources_count,
	.get_aux_resources = qemu_epc_get_aux_resources,
	.bar_access_enable = qemu_epc_bar_access_enable,
	.bar_access_get = qemu_epc_bar_access_get,
	.bar_access_complete = qemu_epc_bar_access_complete,
	.set_legacy_irq = qemu_epc_set_legacy_irq,
};

#ifdef CONFIG_PCIE_EPC_QEMU_INTERRUPT
static void qemu_epc_isr(const void *arg)
{
	const struct device *dev = arg;
	struct qemu_epc_s *qep = dev->data;
	uint32_t status;

	/* The interrupt line can be shared with other devices */
	status = qemu_epc_ctl_read32(qep, QEMU_EPC_CTRL_OFF_DB_STATUS) &
		 (QEMU_EPC_DB_STATUS_PENDING | QEMU_EPC_DB_STATUS_ACCESS);
	if (status == 0U) {
		return;
	}

	/* Acknowledge first, a later event then interrupts again */
	qemu_epc_ctl_write32(qep, QEMU_EPC_CTRL_OFF_DB_STATUS, status);

	if ((status & QEMU_EPC_DB_STATUS_PENDING) != 0U) {
		pcie_epc_doorbell_notify(dev, QEMU_EPC_DB_FUNCNO, 0);
	}

	if ((status & QEMU_EPC_DB_STATUS_ACCESS) != 0U) {
		pcie_epc_bar_access_notify(dev, QEMU_EPC_DB_FUNCNO);
	}
}

static int qemu_epc_irq_init(const struct device *dev)
{
	const struct qemu_epc_config_s *cfg = dev->config;
	struct qemu_epc_s *qep = dev->data;
	uint32_t ctrl = 0;
	unsigned int irq;

	irq = pcie_alloc_irq(cfg->pcie->bdf);
	if (irq == PCIE_CONF_INTR_IRQ_NONE) {
		LOG_ERR("Cannot allocate the interrupt");
		return -ENODEV;
	}

	if (!pcie_connect_dynamic_irq(cfg->pcie->bdf, irq, cfg->irq_priority, qemu_epc_isr, dev,
				      cfg->irq_flags)) {
		LOG_ERR("Cannot connect the interrupt");
		return -EIO;
	}

	qemu_epc_ctl_write32(qep, QEMU_EPC_CTRL_OFF_DB_STATUS,
			     QEMU_EPC_DB_STATUS_PENDING | QEMU_EPC_DB_STATUS_ACCESS);

	if (cfg->has_doorbell) {
		qemu_epc_ctl_write32(qep, QEMU_EPC_CTRL_OFF_DB_OFFSET, cfg->doorbell_offset);
		qemu_epc_ctl_write32(qep, QEMU_EPC_CTRL_OFF_DB_SIZE, cfg->doorbell_width);
		ctrl |= QEMU_EPC_DB_CTRL_ENABLE | cfg->doorbell_bar;
	}

	/* The device model reports whether it interrupts on BAR accesses */
	if (qep->epc1 && (qemu_epc_ctl_read32(qep, QEMU_EPC_ACCESS_FEATURES) &
			  QEMU_EPC_ACCESS_FEATURE_IRQ) != 0U) {
		ctrl |= QEMU_EPC_DB_CTRL_ACCESS_IRQ;
		qep->features.bar_access_notifier = true;
	}

	qemu_epc_ctl_write32(qep, QEMU_EPC_CTRL_OFF_DB_CTRL, ctrl);
	pcie_irq_enable(cfg->pcie->bdf, irq);

	return 0;
}
#endif /* CONFIG_PCIE_EPC_QEMU_INTERRUPT */

static int qemu_epc_map_bar(pcie_bdf_t bdf, uint8_t barno, mm_reg_t *base, size_t *size)
{
	struct pcie_bar mbar;

	if (!pcie_get_mbar(bdf, barno, &mbar)) {
		return -ENODEV;
	}

	device_map(base, mbar.phys_addr, mbar.size, K_MEM_CACHE_NONE);
	if (size != NULL) {
		*size = mbar.size;
	}

	return 0;
}

static int qemu_epc_init(const struct device *dev)
{
	const struct qemu_epc_config_s *cfg = dev->config;
	struct qemu_epc_s *qep = dev->data;
	size_t ctl_size;
	size_t win_pages;
	uintptr_t phys;
	mm_reg_t virt;
	size_t size;
	int ret;

	if (cfg->pcie->bdf == PCIE_BDF_NONE) {
		LOG_ERR("QEMU EPC device not found");
		return -ENODEV;
	}

	pcie_set_cmd(cfg->pcie->bdf, PCIE_CONF_CMDSTAT_MEM | PCIE_CONF_CMDSTAT_MASTER, true);

	ret = qemu_epc_map_bar(cfg->pcie->bdf, QEMU_EPC_BAR_PCI_CFG, &qep->cfg_base, NULL);
	if (ret != 0) {
		LOG_ERR("Cannot map device registers");
		return ret;
	}

	ret = qemu_epc_map_bar(cfg->pcie->bdf, QEMU_EPC_BAR_BAR_CFG, &qep->bar_base, NULL);
	if (ret != 0) {
		LOG_ERR("Cannot map device register for bar");
		return ret;
	}

	ret = qemu_epc_map_bar(cfg->pcie->bdf, QEMU_EPC_BAR_CTRL, &qep->ctl_base, &ctl_size);
	if (ret != 0) {
		LOG_ERR("Cannot map ctrl register");
		return ret;
	}

	qep->pdev = cfg->pcie;
	qep->features = g_qemu_epc_features;
	qep->epc1 = ctl_size >= QEMU_EPC_ACCESS_ABI + sizeof(uint32_t) &&
		    qemu_epc_ctl_read32(qep, QEMU_EPC_ACCESS_ABI) == QEMU_EPC_ACCESS_ABI_EPC1;
	qep->features.bar_access = qep->epc1;

	ret = pcie_epc_init(dev, &g_qemu_epc_dmaheap);
	if (ret != 0) {
		LOG_ERR("Failed to initialize the EPC control");
		return ret;
	}

	phys = qemu_epc_ctl_read64(qep, QEMU_EPC_CTRL_OFF_WIN_START);
	size = qemu_epc_ctl_read64(qep, QEMU_EPC_CTRL_OFF_WIN_SIZE);

	/* The backing bitmap is statically sized, clamp the usable part of
	 * the window accordingly.
	 */
	win_pages = MIN(size / QEMU_EPC_ALIGN_PAGE_SIZE, CONFIG_PCIE_EPC_QEMU_WINDOW_PAGES);
	size = win_pages * QEMU_EPC_ALIGN_PAGE_SIZE;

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
		return ret;
	}

#ifdef CONFIG_PCIE_EPC_QEMU_INTERRUPT
	if (cfg->has_irq) {
		ret = qemu_epc_irq_init(dev);
		if (ret != 0) {
			pcie_epc_mem_exit(dev);
			return ret;
		}
	}
#endif

	return 0;
}

#define QEMU_EPC_IRQ_INIT(n)                                                                       \
	.has_irq = true, .irq_priority = DT_INST_IRQ(n, priority),                                 \
	.irq_flags = DT_INST_IRQ(n, flags),

#define QEMU_EPC_HAS_IRQ(n)                                                                        \
	UTIL_AND(IS_ENABLED(CONFIG_PCIE_EPC_QEMU_INTERRUPT), DT_INST_NODE_HAS_PROP(n, interrupts))

/* The doorbell is the range of a BAR the devicetree node selects */
#define QEMU_EPC_DOORBELL_INIT(n)                                                                  \
	.has_doorbell = true, .doorbell_bar = DT_INST_PROP(n, doorbell_bar),                       \
	.doorbell_width = DT_INST_PROP(n, doorbell_width),                                         \
	.doorbell_offset = DT_INST_PROP(n, doorbell_offset),

#define QEMU_EPC_HAS_DOORBELL(n)                                                                   \
	UTIL_AND(QEMU_EPC_HAS_IRQ(n), DT_INST_NODE_HAS_PROP(n, doorbell_offset))

#define QEMU_EPC_DEVICE_INIT(n)                                                                    \
	BUILD_ASSERT(n == 0, "only one QEMU EPC instance is supported");                           \
	BUILD_ASSERT(DT_INST_PROP(n, max_functions) <= QEMU_EPC_MAX_FUNCTIONS,                     \
		     "too many functions for the QEMU EPC");                                       \
	DEVICE_PCIE_INST_DECLARE(n);                                                               \
	static struct qemu_epc_s qemu_epc_data_##n;                                                \
	static const struct qemu_epc_config_s qemu_epc_config_##n = {                              \
		DEVICE_PCIE_INST_INIT(n, pcie),                                                    \
		.epc = {                                                                           \
			.max_functions = DT_INST_PROP(n, max_functions),                           \
		},                                                                                 \
		IF_ENABLED(QEMU_EPC_HAS_IRQ(n), (QEMU_EPC_IRQ_INIT(n)))                            \
		IF_ENABLED(QEMU_EPC_HAS_DOORBELL(n), (QEMU_EPC_DOORBELL_INIT(n)))                  \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, qemu_epc_init, NULL, &qemu_epc_data_##n, &qemu_epc_config_##n,    \
			      POST_KERNEL, CONFIG_PCIE_EPC_INIT_PRIORITY, &qemu_epc_api);

DT_INST_FOREACH_STATUS_OKAY(QEMU_EPC_DEVICE_INIT)
