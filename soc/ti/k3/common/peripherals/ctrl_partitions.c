/*
 * Copyright (c) 2025 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/arch/common/sys_io.h>

#define K3_UNLOCK_CONTROL_MODULE_(node_id)                                                         \
	const uint32_t conf_##node_id[] = DT_PROP(node_id, ti_unlock_offsets);                     \
	base = DT_REG_ADDR(node_id);                                                               \
	device_map(&base, base, DT_REG_SIZE(node_id), K_MEM_CACHE_NONE);                           \
	ARRAY_FOR_EACH(conf_##node_id, i) {                                                        \
		k3_unlock_partition(conf_##node_id[i] + base,                                      \
				    DT_PROP_BY_IDX(node_id, ti_unlock_keys, 0),                    \
				    DT_PROP_BY_IDX(node_id, ti_unlock_keys, 1));                   \
	}                                                                                          \
	IF_ENABLED(CONFIG_MMU, (k_mem_unmap_phys_bare((uint8_t *)base, DT_REG_SIZE(node_id));))

#define K3_UNLOCK_CONTROL_MODULE(node_id)                                                          \
	IF_ENABLED(DT_NODE_HAS_PROP(node_id, ti_unlock_offsets),                                   \
		   (K3_UNLOCK_CONTROL_MODULE_(node_id)))

#if DT_ANY_COMPAT_HAS_PROP_STATUS_OKAY(ti_control_module, ti_unlock_offsets)
static void k3_unlock_partition(mem_addr_t kick0_address, uint32_t kick0_key, uint32_t kick1_key)
{
	sys_write32(kick0_key, kick0_address);
	sys_write32(kick1_key, kick0_address + 4);
}
#endif

void k3_unlock_all_ctrl_partitions(void)
{
#if DT_ANY_COMPAT_HAS_PROP_STATUS_OKAY(ti_control_module, ti_unlock_offsets)
	uintptr_t base;

	DT_FOREACH_STATUS_OKAY(ti_control_module, K3_UNLOCK_CONTROL_MODULE)
#endif
}
