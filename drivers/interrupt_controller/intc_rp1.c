/*
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Raspberry Pi RP1 MSI-X interrupt controller driver.
 *
 * The RP1 is the PCIe south bridge of the Raspberry Pi 5. Its 61
 * internal interrupt sources are delivered as individual MSI-X
 * vectors; the host MSI proxy turns each MSI write into a host IRQ.
 * This driver programs the RP1 MSI-X table, controls the RP1 source
 * masks and uses the host IRQ numbers provided by the platform.
 *
 * The MSI-X table lives in an RP1 BAR, so it is located through the
 * configuration space of the PCIe root complex that owns the RP1.
 * The host MSI path comes from the MSI proxy referenced through
 * "msi-parent". The RP1 drives its vectors statically, so the generic
 * PCIe MSI core, which allocates vectors through the chosen root
 * complex, is not used.
 */

#define DT_DRV_COMPAT raspberrypi_rp1_intc

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/interrupt_controller/intc_rp1.h>
#include <zephyr/drivers/interrupt_controller/msi_proxy.h>
#include <zephyr/drivers/pcie/cap.h>
#include <zephyr/drivers/pcie/msi.h>
#include <zephyr/drivers/pcie/pcie.h>
#include <zephyr/dt-bindings/interrupt-controller/rp1_irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(intc_rp1, CONFIG_INTC_LOG_LEVEL);

#define RP1_NODE        DT_INST_PARENT(0)
#define PCIE_NODE       DT_PARENT(RP1_NODE)
#define MSI_PARENT_NODE DT_INST_PHANDLE(0, msi_parent)

#define RP1_VECTOR_MASK_BITS 64U

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) <= 1,
	     "Only one RP1 interrupt controller instance is supported");
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(MSI_PARENT_NODE), "RP1 MSI parent must be enabled");
BUILD_ASSERT(RP1_NUM_IRQS < RP1_VECTOR_MASK_BITS,
	     "Vector bitmasks require fewer than 64 RP1 vectors");

#define RP1_PCIE_VENDOR 0x1de4U
#define RP1_PCIE_DEVICE 0x0001U

/* MSI-X CFG register block that sets the selected bits. */
#define RP1_MSIX_CFG_SET 0x800U
/* MSI-X CFG register block that clears the selected bits. */
#define RP1_MSIX_CFG_CLR 0xc00U

/* MSI-X CFG register offset of vector n. */
#define RP1_MSIX_CFG(n) (0x8U + (4U * (n)))

#define RP1_MSIX_CFG_ENABLE  BIT(0)
#define RP1_MSIX_CFG_IACK    BIT(2)
#define RP1_MSIX_CFG_IACK_EN BIT(3)

struct rp1_irq_config {
	DEVICE_MMIO_ROM;
	const struct device *pcie;
	const struct device *msi_parent;
};

struct rp1_irq_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
	/* Set for level sources at init and cleared after IACK on first enable. */
	uint64_t initial_iack_mask;
	bool ready;
};

/* clang-format off */
#define RP1_MAPPED_VECTOR_BIT(node_id, prop, i)                                                    \
	| BIT64(DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 0))

#define RP1_LEVEL_VECTOR_BIT(node_id, prop, i)                                                     \
	| ((DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 1) == RP1_IRQ_TYPE_LEVEL)        \
		   ? BIT64(DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 0))               \
		   : 0ULL)

#define RP1_MSI_CHANNEL(node_id, prop, i)                                                          \
	[DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 0)] =                               \
		DT_MAP_ENTRY_PARENT_SPECIFIER_BY_IDX(node_id, prop, i, 0),

#define RP1_ROUTE_ASSERT(node_id, prop, i)                                                         \
	BUILD_ASSERT(DT_SAME_NODE(DT_MAP_ENTRY_PARENT_BY_IDX(node_id, prop, i),                    \
				  MSI_PARENT_NODE),                                                \
		     "RP1 interrupt-map parent must match msi-parent");                            \
	BUILD_ASSERT(DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 0) < RP1_NUM_IRQS,      \
		     "RP1 interrupt-map vector is out of range");                                  \
	BUILD_ASSERT((DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 1) ==                  \
		      RP1_IRQ_TYPE_EDGE) ||                                                        \
		     (DT_MAP_ENTRY_CHILD_SPECIFIER_BY_IDX(node_id, prop, i, 1) ==                  \
		      RP1_IRQ_TYPE_LEVEL),                                                         \
		     "RP1 interrupt-map flags must use RP1_IRQ_TYPE_EDGE or RP1_IRQ_TYPE_LEVEL");

/* Require exact 0..RP1_NUM_IRQS-1 coverage so designated init cannot silently collide. */
BUILD_ASSERT(DT_MAP_LEN(DT_DRV_INST(0), interrupt_map) == RP1_NUM_IRQS,
	     "RP1 interrupt-map does not cover all vectors");
DT_FOREACH_MAP_ENTRY(DT_DRV_INST(0), interrupt_map, RP1_ROUTE_ASSERT)
BUILD_ASSERT((0ULL DT_FOREACH_MAP_ENTRY(DT_DRV_INST(0), interrupt_map, RP1_MAPPED_VECTOR_BIT)) ==
		     BIT64_MASK(RP1_NUM_IRQS),
	     "RP1 interrupt-map must assign each local vector once");

static const uint32_t rp1_msi_channels[RP1_NUM_IRQS] = {
	DT_FOREACH_MAP_ENTRY(DT_DRV_INST(0), interrupt_map, RP1_MSI_CHANNEL)
};

static const uint64_t rp1_level_mask =
	0ULL DT_FOREACH_MAP_ENTRY(DT_DRV_INST(0), interrupt_map, RP1_LEVEL_VECTOR_BIT);
/* clang-format on */

static uint32_t rp1_intc_read(const struct device *dev, unsigned int off)
{
	return sys_read32(DEVICE_MMIO_GET(dev) + off);
}

static void rp1_intc_write(const struct device *dev, unsigned int off, uint32_t val)
{
	sys_write32(val, DEVICE_MMIO_GET(dev) + off);
}

static void rp1_intc_setup(const struct device *dev)
{
	struct rp1_irq_data *data = dev->data;

	/* Level sources need IACK to retrigger while the source remains asserted. */
	for (uint32_t n = 0U; n < RP1_NUM_IRQS; n++) {
		rp1_intc_write(dev, RP1_MSIX_CFG_CLR + RP1_MSIX_CFG(n),
			       RP1_MSIX_CFG_ENABLE | RP1_MSIX_CFG_IACK_EN);
		if ((rp1_level_mask & BIT64(n)) != 0U) {
			rp1_intc_write(dev, RP1_MSIX_CFG_SET + RP1_MSIX_CFG(n),
				       RP1_MSIX_CFG_IACK_EN);
		}
	}

	data->initial_iack_mask = rp1_level_mask;
	data->ready = true;
}

int rp1_irq_is_enabled(const struct device *dev, unsigned int line)
{
	struct rp1_irq_data *data = dev->data;
	k_spinlock_key_t key;
	int enabled = 0;

	key = k_spin_lock(&data->lock);
	if (data->ready && (line < RP1_NUM_IRQS)) {
		if ((rp1_intc_read(dev, RP1_MSIX_CFG(line)) & RP1_MSIX_CFG_ENABLE) != 0U) {
			enabled = 1;
		}
	}
	k_spin_unlock(&data->lock, key);

	return enabled;
}

void rp1_irq_eoi(const struct device *dev, unsigned int line)
{
	const struct rp1_irq_data *data = dev->data;

	if (!data->ready || (line >= RP1_NUM_IRQS)) {
		return;
	}

	if ((rp1_level_mask & BIT64(line)) != 0U) {
		rp1_intc_write(dev, RP1_MSIX_CFG_SET + RP1_MSIX_CFG(line), RP1_MSIX_CFG_IACK);
	}
}

static bool rp1_scan_cb(const struct pcie_endpoint *ep, pcie_id_t id, void *cb_data)
{
	pcie_bdf_t *bdf = cb_data;

	if (id == PCIE_ID(RP1_PCIE_VENDOR, RP1_PCIE_DEVICE)) {
		*bdf = ep->bdf;
		return false;
	}

	return true;
}

static pcie_bdf_t rp1_find_bdf(const struct device *pcie)
{
	pcie_bdf_t bdf = PCIE_BDF_NONE;
	const struct pcie_scan_opt opt = {
		.ctrl = pcie,
		.bus = 0U,
		.cb = rp1_scan_cb,
		.cb_data = &bdf,
		.flags = PCIE_SCAN_RECURSIVE,
	};
	int ret;

	ret = pcie_scan(&opt);
	if (ret != 0) {
		LOG_ERR("PCIe scan failed: %d", ret);
		return PCIE_BDF_NONE;
	}

	if (bdf == PCIE_BDF_NONE) {
		LOG_ERR("RP1 not found on PCIe controller");
	}

	return bdf;
}

static int rp1_msix_table_addr(const struct pcie_endpoint *ep, uint32_t cap,
			       uintptr_t *phys_addr_out, uint8_t *bir_out, uint32_t *offset_out)
{
	struct pcie_bar bar;
	uint32_t tr, offset;
	size_t table_bytes = (size_t)RP1_NUM_IRQS * PCIE_MSIR_TABLE_ENTRY_SIZE;
	uint8_t bir;

	tr = pcie_conf_read(ep, cap + PCIE_MSIX_TR);
	bir = tr & PCIE_MSIX_TR_BIR;
	if (!pcie_get_mbar(ep, bir, &bar)) {
		LOG_ERR("MSI-X table BAR %u is not a usable memory BAR", bir);
		return -ENOTSUP;
	}

	offset = tr & PCIE_MSIX_TR_OFFSET;
	if ((offset >= bar.size) || (table_bytes > (bar.size - offset)) ||
	    (bar.phys_addr > (UINTPTR_MAX - offset))) {
		LOG_ERR("MSI-X table (offset 0x%x, size 0x%zx) exceeds BAR %u size 0x%zx", offset,
			table_bytes, bir, bar.size);
		return -EINVAL;
	}

	*phys_addr_out = bar.phys_addr + offset;
	*bir_out = bir;
	*offset_out = offset;

	return 0;
}

static int rp1_msix_setup(const struct device *msi_parent, const struct pcie_endpoint *ep)
{
	struct msi_proxy_message messages[RP1_NUM_IRQS];
	size_t table_bytes = (size_t)RP1_NUM_IRQS * PCIE_MSIR_TABLE_ENTRY_SIZE;
	uintptr_t table_phys;
	uint32_t cap, mcr, offset, table_size;
	uint8_t bir;
	uint8_t *table;
	int ret;

	if (!DEVICE_API_IS(msi_proxy, msi_parent)) {
		LOG_ERR("Unsupported MSI parent API");
		return -ENOTSUP;
	}

	cap = pcie_get_cap(ep, PCI_CAP_ID_MSIX);
	if (cap == 0U) {
		LOG_ERR("RP1 has no MSI-X capability");
		return -ENODEV;
	}

	mcr = pcie_conf_read(ep, cap + PCIE_MSIX_MCR);
	table_size = ((mcr & PCIE_MSIX_MCR_TSIZE) >> PCIE_MSIX_MCR_TSIZE_SHIFT) + 1U;
	if (table_size < RP1_NUM_IRQS) {
		LOG_ERR("MSI-X table has %u vectors, expected %d", table_size, RP1_NUM_IRQS);
		return -ENOTSUP;
	}

	for (uint32_t i = 0U; i < RP1_NUM_IRQS; i++) {
		ret = msi_proxy_compose(msi_parent, rp1_msi_channels[i], &messages[i]);
		if (ret != 0) {
			LOG_ERR("Failed to compose MSI message for RP1 vector %u", i);
			return ret;
		}
	}

	ret = rp1_msix_table_addr(ep, cap, &table_phys, &bir, &offset);
	if (ret != 0) {
		return ret;
	}

	device_map((mm_reg_t *)&table, table_phys, table_bytes, K_MEM_CACHE_NONE);

	/* Firmware may have left MSI-X enabled with pending vectors. */
	pcie_conf_write(ep, cap + PCIE_MSIX_MCR, mcr | PCIE_MSIX_MCR_FMASK);

	for (uint32_t i = 0U; i < RP1_NUM_IRQS; i++) {
		struct msix_vector *entry =
			(struct msix_vector *)(table + (i * PCIE_MSIR_TABLE_ENTRY_SIZE));

		sys_write32((uint32_t)messages[i].address, (mm_reg_t)&entry->msg_addr);
		sys_write32((uint32_t)(messages[i].address >> 32), (mm_reg_t)&entry->msg_up_addr);
		sys_write32(messages[i].data, (mm_reg_t)&entry->msg_data);
		sys_write32(0U, (mm_reg_t)&entry->vector_ctrl);
	}

	LOG_DBG("RP1 MSI-X: %u vectors, table BAR %u offset 0x%x", table_size, bir, offset);

	/* Flush posted table writes before unmasking the function. */
	(void)sys_read32((mm_reg_t)table);
	device_unmap((mm_reg_t)table, table_bytes);

	mcr &= ~PCIE_MSIX_MCR_FMASK;
	mcr |= PCIE_MSIX_MCR_EN;
	pcie_conf_write(ep, cap + PCIE_MSIX_MCR, mcr);

	return 0;
}

static int rp1_irq_init(const struct device *dev)
{
	const struct rp1_irq_config *config = dev->config;
	struct rp1_irq_data *data = dev->data;
	struct pcie_endpoint ep;
	pcie_bdf_t bdf;
	uint32_t command;
	int ret;

	if (IS_ENABLED(CONFIG_PCIE_CONTROLLER) &&
	    ((config->pcie == NULL) || !device_is_ready(config->pcie))) {
		LOG_ERR("PCIe root complex is not ready");
		return -ENODEV;
	}

	if ((config->msi_parent == NULL) || !device_is_ready(config->msi_parent)) {
		LOG_ERR("RP1 MSI proxy is not ready");
		return -ENODEV;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(rp1_msi_channels); i++) {
		for (size_t j = i + 1U; j < ARRAY_SIZE(rp1_msi_channels); j++) {
			if (rp1_msi_channels[i] == rp1_msi_channels[j]) {
				LOG_ERR("RP1 vectors %zu and %zu share MSI channel %u", i, j,
					rp1_msi_channels[i]);
				return -ENOTSUP;
			}
		}
	}

	bdf = rp1_find_bdf(config->pcie);
	if (bdf == PCIE_BDF_NONE) {
		return -ENODEV;
	}

	ep.ctrl = config->pcie;
	ep.bdf = bdf;
	/* Write only the command bits, leaving write-one-to-clear status bits alone. */
	command = pcie_conf_read(&ep, PCIE_CONF_CMDSTAT) & UINT16_MAX;
	pcie_conf_write(&ep, PCIE_CONF_CMDSTAT, command | PCIE_CONF_CMDSTAT_MEM);

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	/* Keep every vector disabled while the MSI-X table is rewritten. */
	rp1_intc_setup(dev);

	ret = rp1_msix_setup(config->msi_parent, &ep);
	if (ret != 0) {
		data->ready = false;
		device_unmap(DEVICE_MMIO_GET(dev), DEVICE_MMIO_ROM_PTR(dev)->size);
		*DEVICE_MMIO_RAM_PTR(dev) = 0U;
		pcie_conf_write(&ep, PCIE_CONF_CMDSTAT, command);
		return ret;
	}

	pcie_conf_write(&ep, PCIE_CONF_CMDSTAT,
			command | PCIE_CONF_CMDSTAT_MEM | PCIE_CONF_CMDSTAT_MASTER);

	LOG_INF("RP1 IRQ controller ready: vectors 0..%u", RP1_NUM_IRQS - 1U);

	return 0;
}

void rp1_irq_enable(const struct device *dev, unsigned int line)
{
	struct rp1_irq_data *data = dev->data;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);
	if (data->ready && (line < RP1_NUM_IRQS)) {
		uint64_t mask = BIT64(line);
		unsigned int offset = RP1_MSIX_CFG_SET + RP1_MSIX_CFG(line);

		rp1_intc_write(dev, offset, RP1_MSIX_CFG_ENABLE);
		/* Rearm a level source left waiting for IACK on a warm restart. */
		if ((data->initial_iack_mask & mask) != 0U) {
			rp1_intc_write(dev, offset, RP1_MSIX_CFG_IACK);
			data->initial_iack_mask &= ~mask;
		}
	}
	k_spin_unlock(&data->lock, key);
}

void rp1_irq_disable(const struct device *dev, unsigned int line)
{
	struct rp1_irq_data *data = dev->data;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);
	if (data->ready && (line < RP1_NUM_IRQS)) {
		rp1_intc_write(dev, RP1_MSIX_CFG_CLR + RP1_MSIX_CFG(line), RP1_MSIX_CFG_ENABLE);
		/* Flush the posted write before the caller masks the host path. */
		(void)rp1_intc_read(dev, RP1_MSIX_CFG(line));
	}
	k_spin_unlock(&data->lock, key);
}

/* clang-format off */
#define RP1_IRQ_INIT(n)                                                                            \
	static struct rp1_irq_data rp1_irq_data_##n;                                               \
	static const struct rp1_irq_config rp1_irq_config_##n = {                                  \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		IF_ENABLED(CONFIG_PCIE_CONTROLLER, (.pcie = DEVICE_DT_GET_OR_NULL(PCIE_NODE),))    \
		.msi_parent = DEVICE_DT_GET_OR_NULL(MSI_PARENT_NODE),                              \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, rp1_irq_init, NULL, &rp1_irq_data_##n, &rp1_irq_config_##n,       \
			      PRE_KERNEL_1, CONFIG_RP1_IRQ_INIT_PRIORITY, NULL);
/* clang-format on */

DT_INST_FOREACH_STATUS_OKAY(RP1_IRQ_INIT)
