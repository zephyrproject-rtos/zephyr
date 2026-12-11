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
#if defined(CONFIG_NORDIC_VPR_LAUNCHER_LZ4)
#include <lz4.h>
#endif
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

	if (!IS_ENABLED(CONFIG_SPEED_OPTIMIZATIONS) &&
	    IS_ALIGNED(dst_addr | src_addr, sizeof(uint32_t))) {
		uint32_t *src = (uint32_t *)src_addr;
		uint32_t *dst = (uint32_t *)dst_addr;

		for (size_t i = 0; i < size / sizeof(uint32_t); i++) {
			dst[i] = src[i];
		}
	} else {
		memcpy((void *)dst_addr, (void *)src_addr, size);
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

/* Load the code from the nrf_vpr_launcher_image to the execution memory. Return the size of the
 * code loaded to the execution memory or a negative error code.
 */
static int nordic_vpr_launcher_image_load(const struct nordic_vpr_launcher_config *config,
					  const struct nrf_vpr_launcher_image *img)
{
	if ((img->flags & NRF_VPR_LAUNCHER_IMAGE_FLAG_LZ4) != 0U) {
#if defined(CONFIG_NORDIC_VPR_LAUNCHER_LZ4)
		/* Decompress directly to the execution memory. */
		int len = LZ4_decompress_safe((const char *)img->code, (char *)config->exec_addr,
					      (int)img->size, (int)config->exec_size);

		if (len < 0) {
			LOG_ERR("VPR (%p) code decompression failed (%d)", config->vpr, len);
			return -EIO;
		}

		LOG_DBG("Decompressed VPR (%p) code from %p to %p (%zu -> %d bytes)", config->vpr,
			(void *)img->code, (void *)config->exec_addr, img->size, len);
		return len;
#else
		LOG_ERR("VPR (%p) code is compressed, enable CONFIG_NORDIC_VPR_LAUNCHER_LZ4",
			config->vpr);
		return -ENOTSUP;
#endif
	}

	if (img->size > config->exec_size) {
		LOG_ERR("VPR (%p) code (%zu bytes) exceeds execution memory (%zu bytes)",
			config->vpr, img->size, config->exec_size);
		return -ENOMEM;
	}

	LOG_DBG("Loading VPR (%p) from %p to %p (%zu bytes)", config->vpr, (void *)img->code,
		(void *)config->exec_addr, img->size);
	nordic_vpr_launcher_copy(config->exec_addr, (uintptr_t)img->code, img->size);

	return (int)img->size;
}

static int nordic_vpr_launcher_load(const struct nordic_vpr_launcher_config *config)
{
	size_t size;

	if (config->src_addr != 0) {
		size = config->exec_size;
		LOG_DBG("Loading VPR (%p) from %p to %p (%zu bytes)", config->vpr,
			(void *)config->src_addr, (void *)config->exec_addr, size);
		nordic_vpr_launcher_copy(config->exec_addr, config->src_addr, size);
	} else {
		const struct nrf_vpr_launcher_image *img =
			nordic_vpr_launcher_image_find(config->exec_addr);
		int len;

		if (img == NULL) {
			LOG_DBG("No code found for VPR (%p) at %p", config->vpr,
				(void *)config->exec_addr);
			return 0;
		}

		len = nordic_vpr_launcher_image_load(config, img);
		if (len < 0) {
			return len;
		}
		size = (size_t)len;
	}

#if defined(CONFIG_DCACHE)
	if (size > 0U) {
		LOG_DBG("Writing back cache with loaded VPR (from %p %zu bytes)",
			(void *)config->exec_addr, size);
		sys_cache_data_flush_range((void *)config->exec_addr, size);
	}
#endif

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
