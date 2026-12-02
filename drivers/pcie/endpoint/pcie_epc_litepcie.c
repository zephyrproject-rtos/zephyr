/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright (c) 2026 TOKITA Hiroshi
 */

#define DT_DRV_COMPAT litex_pcie_epc

#include <zephyr/drivers/pcie/endpoint/pcie_epc.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/bitarray.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <errno.h>

/* LitePCIe EPC CSR interface v2 */
#define EPC_CONTROL    0x00U
#define EPC_BAR_BASE   0x04U
#define EPC_BAR_SIZE   0x08U
#define EPC_VERSION    0x10U
#define EPC_ACCESS_INFO     0x14U
#define EPC_ACCESS_OFFSET   0x18U
#define EPC_ACCESS_DATA     0x1cU
#define EPC_ACCESS_RESPONSE 0x20U
#define EPC_ACCESS_DONE     0x24U
#define EPC_OB_SLOT    0x28U
#define EPC_OB_BASE_LO 0x2cU
#define EPC_OB_BASE_HI 0x30U
#define EPC_OB_INFO    0x34U
#define EPC_MSI        0x38U
#define EPC_MSI_STATUS 0x3cU
#define EPC_EV_ENABLE  0x48U

#define EPC_LINK_ENABLE BIT(0)
#define EPC_BAR_ENABLE  BIT(1)
#define EPC_BAR_TRAP    BIT(2)

#define EPC_ABI_VERSION 2U

#define EPC_ACCESS_PENDING   BIT(31)
#define EPC_ACCESS_WRITE     BIT(30)
#define EPC_ACCESS_ID(info)  (((info) >> 8) & 0xffffU)
#define EPC_ACCESS_SEL(info) ((info) & 0xfU)
#define EPC_ACCESS_ERROR     BIT(31)

#define EPC_OB_MAPPED      BIT(0)
#define EPC_OB_ALIGN       4096U
#define EPC_OB_SLOTS(info) ((info) & 0xffffU)
#define EPC_OB_SHIFT(info) (((info) >> 16) & 0xffU)
#define EPC_OB_MAX_SLOTS   64U

#define EPC_MSI_VECTORS    32U
#define EPC_MSI_TIMEOUT_US 1000U

struct litepcie_config {
	/* Must stay first, the device config starts with the EPC config */
	struct pcie_epc_config epc;
	uintptr_t base;
	/* Outbound window, of size 0 without one */
	uintptr_t ob_base;
	size_t ob_size;
	size_t bar_size;
	bool has_irq;
	void (*irq_config)(void);
	struct k_heap *dmaheap;
};

struct litepcie_data {
	/* Must stay first, the device data starts with the EPC control */
	struct pcie_epc_ctrl epc;
	struct pcie_epc_features features;
	struct pcie_epc_mem mem;
	sys_bitarray_t *ob_bitmap;
	size_t ob_slot_size;
	/* Number of slots of the mapping that starts at a slot */
	uint8_t ob_count[EPC_OB_MAX_SLOTS];
	bool bar_set;
	/* BAR 0 is backed by memory accessible to the bus master. */
	bool bar_memory;
	/* The function services the accesses to BAR 0 */
	bool bar_trap;
};

static int litepcie_set_bar(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar)
{
	const struct litepcie_config *cfg = dev->config;
	struct litepcie_data *data = dev->data;
	size_t size = cfg->bar_size;

	if (funcno != 0U || bar->barno != 0 || bar->flags != PCIE_CONF_BAR_MEM_TYPE_32) {
		return -EINVAL;
	}
	if (bar->addr != NULL &&
	    (bar->size != size || (bar->phys_addr & 3U) != 0U ||
	     bar->phys_addr > UINT32_MAX - (size - 1U))) {
		return -EINVAL;
	}
	if (data->epc.started) {
		return -EBUSY;
	}
	data->bar_memory = bar->addr != NULL;
	sys_write32(data->bar_memory ? bar->phys_addr : 0U, cfg->base + EPC_BAR_BASE);
	data->bar_set = true;
	return 0;
}

static void litepcie_clear_bar(const struct device *dev, uint8_t funcno, struct pcie_epf_bar *bar)
{
	const struct litepcie_config *cfg = dev->config;
	struct litepcie_data *data = dev->data;

	if (funcno == 0U && bar->barno == 0) {
		/* Keep the link, the controller terminates the requests to a disabled BAR */
		sys_write32(sys_read32(cfg->base + EPC_CONTROL) & ~EPC_BAR_ENABLE,
			    cfg->base + EPC_CONTROL);
		data->bar_set = false;
	}
}

static int litepcie_start(const struct device *dev)
{
	const struct litepcie_config *cfg = dev->config;
	struct litepcie_data *data = dev->data;
	uint32_t control = EPC_LINK_ENABLE | EPC_BAR_ENABLE;

	if (!data->bar_set || data->bar_memory == data->bar_trap) {
		return -EINVAL;
	}
	if (data->bar_trap) {
		control |= EPC_BAR_TRAP;
	}
	sys_write32(control, cfg->base + EPC_CONTROL);
	if (cfg->has_irq) {
		sys_write32(data->bar_trap ? 1U : 0U, cfg->base + EPC_EV_ENABLE);
	}
	return 0;
}

static int litepcie_stop(const struct device *dev)
{
	const struct litepcie_config *cfg = dev->config;

	sys_write32(0U, cfg->base + EPC_EV_ENABLE);
	sys_write32(0U, cfg->base + EPC_CONTROL);
	return 0;
}

static const struct pcie_epc_features *litepcie_features(const struct device *dev, uint8_t funcno)
{
	struct litepcie_data *data = dev->data;

	return funcno == 0U ? &data->features : NULL;
}

static int litepcie_bar_access_enable(const struct device *dev, uint8_t funcno, uint8_t bar,
				      bool enable)
{
	struct litepcie_data *data = dev->data;

	if (funcno != 0U || bar != 0U) {
		return -EINVAL;
	}
	data->bar_trap = enable;
	return 0;
}

/* The byte selects of a Dword as the offset and the size of the access, 0 if they have holes */
static uint8_t litepcie_sel_size(uint32_t sel, uint8_t *first)
{
	uint8_t size;

	if (sel == 0U) {
		*first = 0U;
		return 0U;
	}
	*first = find_lsb_set(sel) - 1U;
	size = find_msb_set(sel) - *first;
	return (sel == (BIT_MASK(size) << *first)) ? size : 0U;
}

/* Unmask the access interrupt the ISR masked, once the function looked at the accesses */
static void litepcie_access_irq_enable(const struct device *dev)
{
	const struct litepcie_config *cfg = dev->config;
	struct litepcie_data *data = dev->data;

	if (cfg->has_irq && data->bar_trap) {
		sys_write32(1U, cfg->base + EPC_EV_ENABLE);
	}
}

static int litepcie_bar_access_get(const struct device *dev, uint8_t funcno,
				   struct pcie_epc_bar_access *access)
{
	const struct litepcie_config *cfg = dev->config;
	uint32_t info;
	uint8_t first;

	if (funcno != 0U) {
		return -EINVAL;
	}
	info = sys_read32(cfg->base + EPC_ACCESS_INFO);
	if ((info & EPC_ACCESS_PENDING) == 0U) {
		litepcie_access_irq_enable(dev);
		return -EAGAIN;
	}
	/* The request holds until it is completed, a reset of the link withdraws it */
	access->id = EPC_ACCESS_ID(info);
	access->bar = 0U;
	access->write = (info & EPC_ACCESS_WRITE) != 0U;
	access->size = litepcie_sel_size(EPC_ACCESS_SEL(info), &first);
	access->offset = sys_read32(cfg->base + EPC_ACCESS_OFFSET) + first;
	access->value = sys_read32(cfg->base + EPC_ACCESS_DATA) >> (8U * first);
	if (access->size < 4U) {
		access->value &= BIT64_MASK(8U * access->size);
	}
	if (sys_read32(cfg->base + EPC_ACCESS_INFO) != info) {
		litepcie_access_irq_enable(dev);
		return -EAGAIN;
	}
	return 0;
}

static int litepcie_bar_access_complete(const struct device *dev, uint8_t funcno,
					const struct pcie_epc_bar_access *access, int status)
{
	const struct litepcie_config *cfg = dev->config;
	uint32_t done = access->id;
	uint32_t info;
	uint8_t first;

	if (funcno != 0U) {
		return -EINVAL;
	}
	info = sys_read32(cfg->base + EPC_ACCESS_INFO);
	if ((info & EPC_ACCESS_PENDING) == 0U || EPC_ACCESS_ID(info) != access->id) {
		litepcie_access_irq_enable(dev);
		return -ESTALE;
	}
	(void)litepcie_sel_size(EPC_ACCESS_SEL(info), &first);
	if (status != 0) {
		done |= EPC_ACCESS_ERROR;
	}
	sys_write32((uint32_t)access->value << (8U * first), cfg->base + EPC_ACCESS_RESPONSE);
	sys_write32(done, cfg->base + EPC_ACCESS_DONE);
	litepcie_access_irq_enable(dev);
	return 0;
}

static int litepcie_map_addr(const struct device *dev, uint8_t funcno, uintptr_t addr,
			     uint64_t pci_addr, size_t size)
{
	const struct litepcie_config *cfg = dev->config;
	struct litepcie_data *data = dev->data;
	size_t slot;
	size_t count;

	if (funcno != 0U || size == 0U || addr < cfg->ob_base ||
	    addr - cfg->ob_base >= cfg->ob_size || size > cfg->ob_size - (addr - cfg->ob_base) ||
	    (addr - cfg->ob_base) % data->ob_slot_size != 0U || pci_addr % EPC_OB_ALIGN != 0U) {
		return -EINVAL;
	}
	slot = (addr - cfg->ob_base) / data->ob_slot_size;
	count = DIV_ROUND_UP(size, data->ob_slot_size);
	for (size_t i = 0U; i < count; i++) {
		uint64_t base = pci_addr + i * data->ob_slot_size;

		sys_write32(slot + i, cfg->base + EPC_OB_SLOT);
		sys_write32((uint32_t)base | EPC_OB_MAPPED, cfg->base + EPC_OB_BASE_LO);
		sys_write32((uint32_t)(base >> 32), cfg->base + EPC_OB_BASE_HI);
	}
	data->ob_count[slot] = count;
	return 0;
}

static void litepcie_unmap_addr(const struct device *dev, uint8_t funcno, uintptr_t addr)
{
	const struct litepcie_config *cfg = dev->config;
	struct litepcie_data *data = dev->data;
	size_t slot;

	if (funcno != 0U || addr < cfg->ob_base || addr - cfg->ob_base >= cfg->ob_size) {
		return;
	}
	slot = (addr - cfg->ob_base) / data->ob_slot_size;
	for (size_t i = 0U; i < data->ob_count[slot]; i++) {
		sys_write32(slot + i, cfg->base + EPC_OB_SLOT);
		sys_write32(0U, cfg->base + EPC_OB_BASE_LO);
		sys_write32(0U, cfg->base + EPC_OB_BASE_HI);
	}
	data->ob_count[slot] = 0U;
}

/* The MSI capability is fixed in the generated Gowin IP, which does not report its state */
static int litepcie_set_msi(const struct device *dev, uint8_t funcno, uint8_t interrupts)
{
	ARG_UNUSED(dev);

	return (funcno == 0U && BIT(interrupts) <= EPC_MSI_VECTORS) ? 0 : -EINVAL;
}

static int litepcie_get_msi(const struct device *dev, uint8_t funcno)
{
	struct litepcie_data *data = dev->data;

	if (funcno != 0U) {
		return -EINVAL;
	}
	/* One vector, as its encoding in the Multiple Message Enable field */
	return data->epc.started ? 0 : -ENOTCONN;
}

static int litepcie_raise_irq(const struct device *dev, uint8_t funcno, enum pcie_epc_irq_type type,
			      uint16_t interrupt_num)
{
	const struct litepcie_config *cfg = dev->config;

	if (funcno != 0U || interrupt_num < 1U || interrupt_num > EPC_MSI_VECTORS) {
		return -EINVAL;
	}
	if (type != PCIE_EPC_IRQ_MSI) {
		return -ENOTSUP;
	}
	/* The previous message is handed to the hard IP in a few clock cycles */
	if (!WAIT_FOR(sys_read32(cfg->base + EPC_MSI_STATUS) == 0U, EPC_MSI_TIMEOUT_US,
		      k_busy_wait(10U))) {
		return -EBUSY;
	}
	sys_write32(interrupt_num - 1U, cfg->base + EPC_MSI);
	return 0;
}

/* No write_header: the configuration header is fixed in the generated Gowin IP */
static DEVICE_API(pcie_epc, litepcie_api) = {
	.set_bar = litepcie_set_bar,
	.clear_bar = litepcie_clear_bar,
	.map_addr = litepcie_map_addr,
	.unmap_addr = litepcie_unmap_addr,
	.set_msi = litepcie_set_msi,
	.get_msi = litepcie_get_msi,
	.raise_irq = litepcie_raise_irq,
	.start = litepcie_start,
	.stop = litepcie_stop,
	.get_features = litepcie_features,
	.bar_access_enable = litepcie_bar_access_enable,
	.bar_access_get = litepcie_bar_access_get,
	.bar_access_complete = litepcie_bar_access_complete,
};

static __maybe_unused void litepcie_isr(const struct device *dev)
{
	const struct litepcie_config *cfg = dev->config;

	/* The source is a level: it stays masked until the function has taken the access */
	sys_write32(0U, cfg->base + EPC_EV_ENABLE);
	pcie_epc_bar_access_notify(dev, 0U);
}

static int litepcie_init(const struct device *dev)
{
	const struct litepcie_config *cfg = dev->config;
	struct litepcie_data *data = dev->data;
	uint32_t info;
	int ret;

	if (sys_read32(cfg->base + EPC_VERSION) != EPC_ABI_VERSION) {
		return -ENODEV;
	}
	litepcie_stop(dev);
	if (sys_read32(cfg->base + EPC_BAR_SIZE) != cfg->bar_size) {
		return -EINVAL;
	}
	ret = pcie_epc_init(dev, cfg->dmaheap);
	if (ret != 0) {
		return ret;
	}

	data->features.bar_reserved = 0x3eU;
	data->features.bar_fixed_size[0] = cfg->bar_size;
	data->features.align = 4U;
	data->features.msi_capable = 1U;
	data->features.bar_access = 1U;
	data->features.bar_access_notifier = cfg->has_irq ? 1U : 0U;

	if (cfg->ob_size != 0U) {
		info = sys_read32(cfg->base + EPC_OB_INFO);
		data->ob_slot_size = BIT(EPC_OB_SHIFT(info));
		if (EPC_OB_SLOTS(info) > EPC_OB_MAX_SLOTS ||
		    EPC_OB_SLOTS(info) * data->ob_slot_size != cfg->ob_size) {
			return -EINVAL;
		}
		data->mem = (struct pcie_epc_mem){
			.virt_base = (void *)cfg->ob_base,
			.phys_base = cfg->ob_base,
			.size = cfg->ob_size,
			.page_size = data->ob_slot_size,
			.bitmap = data->ob_bitmap,
		};
		ret = pcie_epc_mem_multi_init(dev, &data->mem, 1);
		if (ret != 0) {
			return ret;
		}
	}

	if (cfg->has_irq) {
		cfg->irq_config();
	}
	return 0;
}

#define LITEPCIE_IRQ_CONFIG(n)                                                                     \
	static void litepcie_irq_config_##n(void)                                                  \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), litepcie_isr,               \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}

#if CONFIG_PCIE_EPC_LITEPCIE_DMA_HEAP_SIZE > 0
K_HEAP_DEFINE(litepcie_dmaheap, CONFIG_PCIE_EPC_LITEPCIE_DMA_HEAP_SIZE);
#define LITEPCIE_DMAHEAP &litepcie_dmaheap
#else
#define LITEPCIE_DMAHEAP NULL
#endif

#define LITEPCIE_DEFINE(n)                                                                         \
	IF_ENABLED(DT_INST_IRQ_HAS_IDX(n, 0), (LITEPCIE_IRQ_CONFIG(n)))                           \
	SYS_BITARRAY_DEFINE_STATIC(litepcie_ob_bitmap_##n, EPC_OB_MAX_SLOTS);                      \
	static struct litepcie_data litepcie_data_##n = {                                          \
		.ob_bitmap = &litepcie_ob_bitmap_##n,                                              \
	};                                                                                         \
	static const struct litepcie_config litepcie_cfg_##n = {                                   \
		.epc = {                                                                           \
			.max_functions = DT_INST_PROP(n, max_functions),                           \
		},                                                                                 \
		.base = DT_INST_REG_ADDR_BY_IDX(n, 0),                                             \
		.ob_base = COND_CODE_1(DT_INST_REG_HAS_IDX(n, 1),                                  \
				       (DT_INST_REG_ADDR_BY_IDX(n, 1)), (0U)),                     \
		.ob_size = COND_CODE_1(DT_INST_REG_HAS_IDX(n, 1),                                  \
				       (DT_INST_REG_SIZE_BY_IDX(n, 1)), (0U)),                     \
		.bar_size = DT_INST_PROP(n, bar0_size),                                            \
		.has_irq = DT_INST_IRQ_HAS_IDX(n, 0),                                              \
		.irq_config = COND_CODE_1(DT_INST_IRQ_HAS_IDX(n, 0),                               \
					  (litepcie_irq_config_##n), (NULL)),                      \
		.dmaheap = LITEPCIE_DMAHEAP,                                                       \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, litepcie_init, NULL, &litepcie_data_##n, &litepcie_cfg_##n,       \
			      POST_KERNEL, CONFIG_PCIE_EPC_INIT_PRIORITY, &litepcie_api);

DT_INST_FOREACH_STATUS_OKAY(LITEPCIE_DEFINE)
