/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nordic_nrf_vpr_coprocessor

#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)
#include <zephyr/drivers/pinctrl.h>
#endif

#include <nrf_vpr_launcher.h>
#include <hal/nrf_vpr.h>
#if (DT_ANY_INST_HAS_BOOL_STATUS_OKAY(enable_secure) || \
	 DT_ANY_INST_HAS_BOOL_STATUS_OKAY(enable_dma_secure)) && \
	!defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
#include <hal/nrf_spu.h>
#endif
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(hibernation_ram_block)
#include <hal/nrf_memconf.h>
#endif

LOG_MODULE_REGISTER(nordic_vpr_launcher, CONFIG_NORDIC_VPR_LAUNCHER_LOG_LEVEL);

struct nordic_vpr_launcher_config {
	NRF_VPR_Type *vpr;
	uintptr_t exec_addr;
	bool enable_secure;
	bool enable_dma_secure;
	/* Size of the execution memory. */
	size_t exec_size;
	/* Address of the code to be loaded (source-memory). 0 if source-memory is not specified,
	 * in that case the code is searched in the nrf_vpr_launcher_image section.
	 */
	uintptr_t src_addr;
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(hibernation_ram_block)
	int32_t ram_block_id;
#endif
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)
	const struct pinctrl_dev_config *pcfg;
#endif
};

/* Copy code to the execution memory. If source and destination are 8 byte aligned then
 * optimized copying is used.
 */
static void nordic_vpr_launcher_copy(uintptr_t dst_addr, uintptr_t src_addr, size_t size)
{
	uint32_t *src = (uint32_t *)src_addr;
	uint32_t *dst = (uint32_t *)dst_addr;

	if (!IS_ENABLED(CONFIG_SPEED_OPTIMIZATIONS) &&
	    IS_ALIGNED(dst_addr | src_addr, sizeof(uint32_t))) {

		for (size_t i = 0; i < size / sizeof(uint32_t); i++) {
			*dst++ = *src++;
		}
		/* Remaining bytes (< 4 bytes) copy using memcpy. */
		size = size & 0x3;
	}

	if (size > 0) {
		memcpy((void *)dst, (void *)src, size);
	}
}

/* Find the code in the nrf_vpr_launcher_image section. Image is matched by the address
 * which VPR starts executing from.
 */
static const struct nrf_vpr_launcher_image *nordic_vpr_launcher_image_find(uintptr_t exec_addr)
{
	STRUCT_SECTION_FOREACH(nrf_vpr_launcher_image, img) {
		if (img->start_addr == exec_addr) {
			return img;
		}
	}

	return NULL;
}

static int nordic_vpr_launcher_load(const struct nordic_vpr_launcher_config *config)
{
	uintptr_t src_addr = config->src_addr;
	size_t size = config->exec_size;

	if (src_addr == 0) {
		const struct nrf_vpr_launcher_image *img =
			nordic_vpr_launcher_image_find(config->exec_addr);

		if (img == NULL) {
			LOG_DBG("No code found for VPR (%p) at %p", config->vpr,
				(void *)config->exec_addr);
			return 0;
		}

		if (img->size > config->exec_size) {
			LOG_ERR("VPR (%p) code (%zu bytes) exceeds execution memory (%zu bytes)",
				config->vpr, img->size, config->exec_size);
			return -ENOMEM;
		}

		src_addr = (uintptr_t)img->code;
		size = img->size;
	}

	if (size == 0U) {
		return 0;
	}

	LOG_DBG("Loading VPR (%p) from %p to %p (%zu bytes)", config->vpr, (void *)src_addr,
		(void *)config->exec_addr, size);
	nordic_vpr_launcher_copy(config->exec_addr, src_addr, size);
	(void)sys_cache_data_flush_range((void *)config->exec_addr, size);

	return 0;
}

static int nordic_vpr_launcher_init(const struct device *dev)
{
	const struct nordic_vpr_launcher_config *config = dev->config;

	/* Do nothing if execution memory is not specified for a given VPR. */
	if (config->exec_addr == 0) {
		return 0;
	}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)
	/* Apply the pin configuration (routing, drive, pull) for VPR-owned pins. */
	if (config->pcfg != NULL) {
		int ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);

		if (ret < 0) {
			LOG_ERR("Failed to apply pinctrl state (%d)", ret);
			return ret;
		}
	}
#endif

	/* Load the code from source-memory if specified in DT. Otherwise, from the matching
	 * nrf_vpr_launcher_image section entry (if any).
	 */
	int err = nordic_vpr_launcher_load(config);

	if (err < 0) {
		return err;
	}

#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
#if DT_ANY_INST_HAS_BOOL_STATUS_OKAY(enable_secure)
	if (config->enable_secure) {
		nrf_spu_periph_perm_secattr_set(NRF_SPU00,
						nrf_address_slave_get((uint32_t)config->vpr),
						true);
	}
#endif
#if DT_ANY_INST_HAS_BOOL_STATUS_OKAY(enable_dma_secure)
	if (config->enable_dma_secure) {
		nrf_spu_periph_perm_dmasec_set(NRF_SPU00,
						nrf_address_slave_get((uint32_t)config->vpr),
						true);
	}
#endif
#endif
	LOG_DBG("Launching VPR (%p) from %p", config->vpr, (void *)config->exec_addr);
	nrf_vpr_initpc_set(config->vpr, config->exec_addr);
	nrf_vpr_cpurun_set(config->vpr, true);

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(hibernation_ram_block)
	/* Enable retention of the RAM block used for VPR hibernation. */
	if (config->ram_block_id >= 0) {
		nrf_memconf_ramblock_control_mask_enable_set(NRF_MEMCONF, config->ram_block_id / 32,
							 BIT(config->ram_block_id % 32), true);
		nrf_memconf_ramblock_ret_mask_enable_set(NRF_MEMCONF, config->ram_block_id / 32,
							 BIT(config->ram_block_id % 32), true);
	}
#endif

	return 0;
}

#define NEEDS_COPYING(inst) UTIL_AND(DT_INST_NODE_HAS_PROP(inst, execution_memory),                \
				     DT_INST_NODE_HAS_PROP(inst, source_memory))

#define NORDIC_VPR_LAUNCHER_DEFINE(inst)                                                           \
	IF_ENABLED(NEEDS_COPYING(inst),                                                            \
		   (BUILD_ASSERT((DT_REG_SIZE(DT_INST_PHANDLE(inst, execution_memory)) <=          \
				  DT_REG_SIZE(DT_INST_PHANDLE(inst, source_memory))),              \
				 "Execution memory exceeds source memory size");))                 \
                                                                                                   \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, pinctrl_0), (PINCTRL_DT_INST_DEFINE(inst);))        \
                                                                                                   \
	static const struct nordic_vpr_launcher_config config##inst = {                            \
		.vpr = (NRF_VPR_Type *)DT_INST_REG_ADDR(inst),                                     \
		IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, execution_memory),                          \
			   (.exec_addr = DT_REG_ADDR(DT_INST_PHANDLE(inst, execution_memory)),     \
			    .exec_size = DT_REG_SIZE(DT_INST_PHANDLE(inst, execution_memory)),))   \
		.enable_secure = DT_INST_PROP(inst, enable_secure),                                \
		.enable_dma_secure = DT_INST_PROP(inst, enable_dma_secure),                        \
		IF_ENABLED(NEEDS_COPYING(inst),                                                    \
			   (.src_addr = DT_REG_ADDR(DT_INST_PHANDLE(inst, source_memory)),))       \
		IF_ENABLED(DT_ANY_INST_HAS_PROP_STATUS_OKAY(hibernation_ram_block),                \
			   (.ram_block_id = DT_INST_PROP_OR(inst, hibernation_ram_block, -1),))    \
		IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, pinctrl_0),                                 \
			   (.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),))                        \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, nordic_vpr_launcher_init, NULL, NULL, &config##inst,           \
			      POST_KERNEL, CONFIG_NORDIC_VPR_LAUNCHER_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(NORDIC_VPR_LAUNCHER_DEFINE)
