/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT infineon_ect_flash_controller

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/cache.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(flash_infineon_ect, CONFIG_FLASH_LOG_LEVEL);

#define IFX_FLASHC_FLASH_CMD          0x0008U
#define IFX_FLASHC_FLASH_CMD_INV      BIT(0)
#define IFX_FLASHC_MAIN_FLASH_SAFETY  0xF400U
#define IFX_FLASHC_WORK_FLASH_SAFETY  0xF500U
#define IFX_FLASHC_FLASH_WRITE_ENABLE BIT(0)

/* IPC structure ch: lock and message */
#define IFX_IPC_ACQUIRE(ch)     (0x0000U + (ch) * 0x20U)
#define IFX_IPC_ACQUIRE_SUCCESS BIT(31)
#define IFX_IPC_NOTIFY(ch)      (0x0008U + (ch) * 0x20U)
#define IFX_IPC_DATA0(ch)       (0x000CU + (ch) * 0x20U)

/* IPC interrupt structure i: bit ch is set when IPC structure ch is released */
#define IFX_IPC_INTR(i)      (0x1000U + (i) * 0x20U)
#define IFX_IPC_INTR_MASK(i) (0x1008U + (i) * 0x20U)

/* IPC interrupt structure 0 starts the system call on the CM0+ */
#define IFX_SROM_NOTIFY BIT(0)

#define IFX_SROM_OP_PROGRAM_ROW        0x06U
#define IFX_SROM_OP_ERASE_SECTOR       0x14U
#define IFX_SROM_OP_BLANK_CHECK        0x2AU
#define IFX_SROM_OP_PROGRAM_WORK_FLASH 0x30U
#define IFX_SROM_OPCODE(op)            ((uint32_t)(op) << 24)
#define IFX_SROM_SKIP_BLANK_CHECK      BIT(16)
#define IFX_SROM_BLOCKING              BIT(8)

#define IFX_SROM_STATUS_MASK      GENMASK(31, 28)
#define IFX_SROM_STATUS_SUCCESS   0xA0000000U
#define IFX_SROM_ERROR_CODE       GENMASK(7, 0)
#define IFX_SROM_FLASH_NOT_ERASED 0xA4U

/* Longest system call is a work flash large sector erase (datasheet SID261) */
#define IFX_SROM_TIMEOUT K_MSEC(160)

/* Code flash page, the largest write block */
#define IFX_ECT_ROW_SIZE 512U

/* Work flash starts here in the eCT memory map, code flash lies below it */
#define IFX_ECT_WORK_FLASH_BASE 0x14000000U

struct ifx_ect_flash_controller_config {
	mem_addr_t flashc;
	mem_addr_t ipc;
	void (*irq_config)(void);
	/* IPC structure reserved for this core's system calls */
	uint8_t ipc_channel;
	/* IPC interrupt structure that signals its release */
	uint8_t ipc_intr;
};

struct ifx_ect_flash_controller_data {
	struct k_mutex lock;
	struct k_sem done;
	/* System call arguments, word 0 returns the status */
	uint32_t args[4];
	/* Data to program, the SROM reads it from SRAM */
	uint8_t buf[IFX_ECT_ROW_SIZE] __aligned(4);
};

struct ifx_ect_flash_config {
	const struct device *controller;
	uint32_t base_addr;
	uint32_t region_size;
	uint32_t write_block_size;
	uint32_t erase_block_size;
};

struct ifx_ect_flash_data {
	struct flash_parameters params;
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	struct flash_pages_layout layout;
#endif
};

static inline bool is_work_flash_region(uint32_t base)
{
	return base >= IFX_ECT_WORK_FLASH_BASE;
}

static void ifx_cache_invalidate(const struct device *controller, uint32_t addr, size_t len)
{
	const struct ifx_ect_flash_controller_config *cfg = controller->config;

	sys_write32(IFX_FLASHC_FLASH_CMD_INV, cfg->flashc + IFX_FLASHC_FLASH_CMD);

#if defined(CONFIG_DCACHE)
	sys_cache_data_invd_range((void *)addr, len);
#else
	ARG_UNUSED(addr);
	ARG_UNUSED(len);
#endif
}

static void ifx_ect_srom_isr(const struct device *controller)
{
	const struct ifx_ect_flash_controller_config *cfg = controller->config;
	struct ifx_ect_flash_controller_data *ctrl = controller->data;

	/* The interrupt structure can also carry the other core's release */
	if ((sys_read32(cfg->ipc + IFX_IPC_INTR(cfg->ipc_intr)) & BIT(cfg->ipc_channel)) == 0U) {
		return;
	}

	sys_write32(BIT(cfg->ipc_channel), cfg->ipc + IFX_IPC_INTR(cfg->ipc_intr));

	k_sem_give(&ctrl->done);
}

/* Runs the system call in the controller's args on the CM0+ and waits for its release */
static int ifx_ect_srom_call(const struct device *controller)
{
	const struct ifx_ect_flash_controller_config *cfg = controller->config;
	struct ifx_ect_flash_controller_data *ctrl = controller->data;

	if ((sys_read32(cfg->ipc + IFX_IPC_ACQUIRE(cfg->ipc_channel)) &
	     IFX_IPC_ACQUIRE_SUCCESS) == 0U) {
		return -EBUSY;
	}

	k_sem_reset(&ctrl->done);

	/* The arguments must be in SRAM before the CM0+ is notified */
	barrier_dmem_fence_full();
	sys_write32((uint32_t)ctrl->args, cfg->ipc + IFX_IPC_DATA0(cfg->ipc_channel));
	sys_write32(IFX_SROM_NOTIFY, cfg->ipc + IFX_IPC_NOTIFY(cfg->ipc_channel));

	if (k_sem_take(&ctrl->done, IFX_SROM_TIMEOUT) != 0) {
		return -ETIMEDOUT;
	}

	if ((ctrl->args[0] & IFX_SROM_STATUS_MASK) != IFX_SROM_STATUS_SUCCESS) {
		return -EIO;
	}

	return 0;
}

static int ifx_ect_flash_program(const struct ifx_ect_flash_config *cfg, uint32_t addr,
				 const uint8_t *src)
{
	struct ifx_ect_flash_controller_data *ctrl = cfg->controller->data;
	uint8_t opcode = IFX_SROM_OP_PROGRAM_ROW;

	if (is_work_flash_region(cfg->base_addr)) {
		opcode = IFX_SROM_OP_PROGRAM_WORK_FLASH;
	}

	memcpy(ctrl->buf, src, cfg->write_block_size);

	ctrl->args[0] = IFX_SROM_OPCODE(opcode) | IFX_SROM_SKIP_BLANK_CHECK | IFX_SROM_BLOCKING;
	/* SROM data size code is log2 of the program size in bytes */
	ctrl->args[1] = LOG2(cfg->write_block_size);
	ctrl->args[2] = addr;
	ctrl->args[3] = (uint32_t)ctrl->buf;

	return ifx_ect_srom_call(cfg->controller);
}

/* Erased work flash reads back undefined data, so blank check each write block first */
static int ifx_ect_work_flash_read(const struct device *dev, uint32_t addr, uint8_t *dst,
				   size_t len)
{
	const struct ifx_ect_flash_config *cfg = dev->config;
	struct ifx_ect_flash_data *dev_data = dev->data;
	struct ifx_ect_flash_controller_data *ctrl = cfg->controller->data;
	uint32_t block;
	size_t chunk;
	int ret;

	while (len > 0) {
		block = ROUND_DOWN(addr, cfg->write_block_size);
		chunk = MIN(len, block + cfg->write_block_size - addr);

		ctrl->args[0] = IFX_SROM_OPCODE(IFX_SROM_OP_BLANK_CHECK);
		ctrl->args[1] = block;
		/* SROM takes the number of words to check minus one */
		ctrl->args[2] = cfg->write_block_size / sizeof(uint32_t) - 1U;

		ret = ifx_ect_srom_call(cfg->controller);
		if (ret == 0) {
			memset(dst, dev_data->params.erase_value, chunk);
		} else if ((ctrl->args[0] & IFX_SROM_ERROR_CODE) == IFX_SROM_FLASH_NOT_ERASED) {
			memcpy(dst, (const void *)addr, chunk);
		} else {
			LOG_ERR("Blank check failed at 0x%08x (%d, status 0x%08x)", block, ret,
				ctrl->args[0]);
			return ret;
		}

		addr += chunk;
		dst += chunk;
		len -= chunk;
	}

	return 0;
}

static int ifx_ect_flash_read(const struct device *dev, off_t offset, void *data, size_t len)
{
	const struct ifx_ect_flash_config *cfg = dev->config;
	struct ifx_ect_flash_controller_data *ctrl = cfg->controller->data;
	uint32_t addr;
	int ret = 0;

	if (len == 0) {
		return 0;
	}

	if (offset < 0) {
		LOG_DBG("Negative offset %ld", (long)offset);
		return -EINVAL;
	}

	if (offset > cfg->region_size) {
		LOG_DBG("Offset 0x%lx past region size 0x%x", (long)offset, cfg->region_size);
		return -EINVAL;
	}

	if ((cfg->region_size - offset) < len) {
		LOG_DBG("Len %zu at 0x%lx past region size 0x%x", len, (long)offset,
			cfg->region_size);
		return -EINVAL;
	}

	addr = cfg->base_addr + offset;

	k_mutex_lock(&ctrl->lock, K_FOREVER);

	ifx_cache_invalidate(cfg->controller, addr, len);

	if (is_work_flash_region(cfg->base_addr)) {
		ret = ifx_ect_work_flash_read(dev, addr, data, len);
	} else {
		memcpy(data, (const void *)addr, len);
	}

	k_mutex_unlock(&ctrl->lock);

	return ret;
}

static int ifx_ect_flash_write(const struct device *dev, off_t offset, const void *data,
				size_t len)
{
	const struct ifx_ect_flash_config *cfg = dev->config;
	struct ifx_ect_flash_controller_data *ctrl = cfg->controller->data;
	const uint8_t *src = data;
	uint32_t addr;
	int ret = 0;

	if (len == 0) {
		return 0;
	}

	if (offset < 0) {
		LOG_DBG("Negative offset %ld", (long)offset);
		return -EINVAL;
	}

	if (offset > cfg->region_size) {
		LOG_DBG("Offset 0x%lx past region size 0x%x", (long)offset, cfg->region_size);
		return -EINVAL;
	}

	if ((offset % cfg->write_block_size) != 0 || (len % cfg->write_block_size) != 0) {
		LOG_DBG("Offset 0x%lx or len %zu not aligned to %u", (long)offset, len,
			cfg->write_block_size);
		return -EINVAL;
	}

	if ((cfg->region_size - offset) < len) {
		LOG_DBG("Len %zu at 0x%lx past region size 0x%x", len, (long)offset,
			cfg->region_size);
		return -EINVAL;
	}

	addr = cfg->base_addr + offset;

	k_mutex_lock(&ctrl->lock, K_FOREVER);

	while (len > 0) {
		ret = ifx_ect_flash_program(cfg, addr, src);
		if (ret != 0) {
			LOG_ERR("Write failed at 0x%08x (%d, status 0x%08x)", addr, ret,
				ctrl->args[0]);
			break;
		}

		addr += cfg->write_block_size;
		src += cfg->write_block_size;
		len -= cfg->write_block_size;
	}

	k_mutex_unlock(&ctrl->lock);
	return ret;
}

static int ifx_ect_flash_erase(const struct device *dev, off_t offset, size_t size)
{
	const struct ifx_ect_flash_config *cfg = dev->config;
	struct ifx_ect_flash_controller_data *ctrl = cfg->controller->data;
	uint32_t addr;
	int ret = 0;

	if (size == 0) {
		return 0;
	}

	if (offset < 0) {
		LOG_DBG("Negative offset %ld", (long)offset);
		return -EINVAL;
	}

	if (offset > cfg->region_size) {
		LOG_DBG("Offset 0x%lx past region size 0x%x", (long)offset, cfg->region_size);
		return -EINVAL;
	}

	if ((offset % cfg->erase_block_size) != 0 || (size % cfg->erase_block_size) != 0) {
		LOG_DBG("Offset 0x%lx or size %zu not aligned to %u", (long)offset, size,
			cfg->erase_block_size);
		return -EINVAL;
	}

	if ((cfg->region_size - offset) < size) {
		LOG_DBG("Size %zu at 0x%lx past region size 0x%x", size, (long)offset,
			cfg->region_size);
		return -EINVAL;
	}

	addr = cfg->base_addr + offset;

	k_mutex_lock(&ctrl->lock, K_FOREVER);

	while (size > 0) {
		ctrl->args[0] = IFX_SROM_OPCODE(IFX_SROM_OP_ERASE_SECTOR) | IFX_SROM_BLOCKING;
		ctrl->args[1] = addr;

		ret = ifx_ect_srom_call(cfg->controller);
		if (ret != 0) {
			LOG_ERR("Erase failed at 0x%08x (%d, status 0x%08x)", addr, ret,
				ctrl->args[0]);
			break;
		}

		addr += cfg->erase_block_size;
		size -= cfg->erase_block_size;
	}

	k_mutex_unlock(&ctrl->lock);
	return ret;
}

static const struct flash_parameters *ifx_ect_flash_get_parameters(const struct device *dev)
{
	struct ifx_ect_flash_data *dev_data = dev->data;

	return &dev_data->params;
}

static int ifx_ect_flash_get_size(const struct device *dev, uint64_t *size)
{
	const struct ifx_ect_flash_config *cfg = dev->config;

	*size = cfg->region_size;
	return 0;
}

#if defined(CONFIG_FLASH_PAGE_LAYOUT)
static void ifx_ect_flash_page_layout(const struct device *dev,
				      const struct flash_pages_layout **layout,
				      size_t *layout_size)
{
	struct ifx_ect_flash_data *dev_data = dev->data;

	*layout = &dev_data->layout;
	*layout_size = 1;
}
#endif

static int ifx_ect_flash_init(const struct device *dev)
{
	const struct ifx_ect_flash_config *cfg = dev->config;
	const struct ifx_ect_flash_controller_config *ctrl_cfg = cfg->controller->config;

	if (!device_is_ready(cfg->controller)) {
		return -ENODEV;
	}

	if (is_work_flash_region(cfg->base_addr)) {
		sys_set_bits(ctrl_cfg->flashc + IFX_FLASHC_WORK_FLASH_SAFETY,
			     IFX_FLASHC_FLASH_WRITE_ENABLE);
	} else {
		sys_set_bits(ctrl_cfg->flashc + IFX_FLASHC_MAIN_FLASH_SAFETY,
			     IFX_FLASHC_FLASH_WRITE_ENABLE);
	}

	return 0;
}

static int ifx_ect_flash_controller_init(const struct device *controller)
{
	const struct ifx_ect_flash_controller_config *cfg = controller->config;
	struct ifx_ect_flash_controller_data *ctrl = controller->data;

	k_mutex_init(&ctrl->lock);
	k_sem_init(&ctrl->done, 0, 1);

	cfg->irq_config();
	sys_set_bits(cfg->ipc + IFX_IPC_INTR_MASK(cfg->ipc_intr), BIT(cfg->ipc_channel));

	return 0;
}

static DEVICE_API(flash, ifx_ect_flash_api) = {
	.read = ifx_ect_flash_read,
	.write = ifx_ect_flash_write,
	.erase = ifx_ect_flash_erase,
	.get_parameters = ifx_ect_flash_get_parameters,
	.get_size = ifx_ect_flash_get_size,
#if defined(CONFIG_FLASH_PAGE_LAYOUT)
	.page_layout = ifx_ect_flash_page_layout,
#endif
};

#define IFX_FLASH_REGION_DEFINE(node_id)						\
	static struct ifx_ect_flash_data ifx_data_##node_id = {				\
		.params = {								\
			.write_block_size =						\
				DT_PROP(node_id, write_block_size),			\
			.erase_value = 0xFF,						\
		},									\
		IF_ENABLED(CONFIG_FLASH_PAGE_LAYOUT,					\
			(.layout = {							\
				.pages_count = DT_REG_SIZE(node_id) /			\
					DT_PROP(node_id, erase_block_size),		\
				.pages_size  =						\
					DT_PROP(node_id, erase_block_size),		\
			},))								\
	};										\
											\
	static const struct ifx_ect_flash_config ifx_cfg_##node_id = {			\
		.controller       = DEVICE_DT_GET(DT_GPARENT(node_id)),			\
		.base_addr        = DT_REG_ADDR(node_id),				\
		.region_size      = DT_REG_SIZE(node_id),				\
		.write_block_size = DT_PROP(node_id, write_block_size),			\
		.erase_block_size = DT_PROP(node_id, erase_block_size),			\
	};										\
											\
	DEVICE_DT_DEFINE(DT_PARENT(node_id), ifx_ect_flash_init, NULL,			\
			 &ifx_data_##node_id, &ifx_cfg_##node_id,			\
			 POST_KERNEL, CONFIG_FLASH_INIT_PRIORITY,			\
			 &ifx_ect_flash_api);

/* Each region node holds one soc-nv-flash node */
#define IFX_FLASH_REGION_INIT(node_id) DT_FOREACH_CHILD(node_id, IFX_FLASH_REGION_DEFINE)

/* The controller data is shared with the CM0+, so it must not be cached */
#define IFX_FLASH_CONTROLLER_DEFINE(n)							\
	static void ifx_ect_irq_config_##n(void)					\
	{										\
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority),			\
			    ifx_ect_srom_isr, DEVICE_DT_INST_GET(n), 0);		\
		irq_enable(DT_INST_IRQN(n));						\
	}										\
											\
	static struct ifx_ect_flash_controller_data ifx_ctrl_data_##n __nocache;	\
											\
	static const struct ifx_ect_flash_controller_config ifx_ctrl_cfg_##n = {	\
		.flashc      = DT_INST_REG_ADDR(n),					\
		.ipc         = DT_REG_ADDR(DT_INST_PHANDLE(n, ipc_configs)),		\
		.irq_config  = ifx_ect_irq_config_##n,					\
		.ipc_channel = DT_INST_PHA(n, ipc_configs, channel),			\
		.ipc_intr    = DT_INST_PHA(n, ipc_configs, interrupt),			\
	};										\
											\
	DEVICE_DT_INST_DEFINE(n, ifx_ect_flash_controller_init, NULL,			\
			      &ifx_ctrl_data_##n, &ifx_ctrl_cfg_##n, PRE_KERNEL_1,	\
			      CONFIG_FLASH_INIT_PRIORITY, NULL);			\
											\
	DT_INST_FOREACH_CHILD_STATUS_OKAY(n, IFX_FLASH_REGION_INIT)

DT_INST_FOREACH_STATUS_OKAY(IFX_FLASH_CONTROLLER_DEFINE)
