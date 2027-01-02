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
	bool c_array;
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

static int nordic_vpr_launch(const struct nordic_vpr_launcher_config *config,
			     const struct nrf_vpr_launcher_image *img)
{
	if (img->size > config->exec_size) {
		LOG_ERR("VPR (%p) code (%zu bytes) exceeds execution memory (%zu bytes)",
			config->vpr, img->size, config->exec_size);
		return -ENOMEM;
	}

	LOG_DBG("Loading VPR (%p) from %p to %p (%zu bytes)", config->vpr, (void *)img->code,
		(void *)config->exec_addr, img->size);
	memcpy((void *)config->exec_addr, img->code, img->size);
	(void)sys_cache_data_flush_range((void *)config->exec_addr, img->size);

	return 0;
}

static int nordic_vpr_launcher_load(const struct nordic_vpr_launcher_config *config)
{
	const struct nrf_vpr_launcher_image *img;
	struct nrf_vpr_launcher_image dt_img;

	if (config->c_array) {
		img = nordic_vpr_launcher_image_find(config->exec_addr);
		if (img == NULL) {
			LOG_DBG("No code found for VPR (%p) at %p", config->vpr,
				(void *)config->exec_addr);
			return -EINVAL;
		}
	} else if (config->src_addr != 0) {
		dt_img.start_addr = config->exec_addr;
		dt_img.size = config->exec_size;
		dt_img.code = (const uint8_t *)config->src_addr;
		dt_img.flags = 0;
		img = &dt_img;
	} else {
		/* XIP execution: do nothing. */
		return 0;
	}

	return nordic_vpr_launch(config, img);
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
	BUILD_ASSERT(!UTIL_AND(DT_INST_PROP(inst, c_array),                                        \
			       DT_INST_NODE_HAS_PROP(inst, source_memory)),                        \
		     "C array and source memory cannot be used together");                         \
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
		.c_array = DT_INST_PROP(inst, c_array),                                            \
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
