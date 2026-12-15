/*
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Route BCM2712 MIP channels to the GIC using their devicetree maps.
 */

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/drivers/interrupt_controller/intc_rp1.h>
#include <zephyr/drivers/interrupt_controller/msi_proxy.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "soc_irq.h"

#define DT_DRV_COMPAT brcm_bcm2712_mip

LOG_MODULE_REGISTER(soc_irq, LOG_LEVEL_ERR);

enum irq_route_state {
	IRQ_ROUTE_NONE,
	IRQ_ROUTE_READY,
	IRQ_ROUTE_INVALID,
};

struct irq_route {
	const struct device *mip;
	unsigned int channel;
	unsigned int source_line;
	bool has_source;
};

/* MIP route indexed by GIC INTID. */
struct mip_intid_route {
	/* Store the DT instance number plus one so zero marks an unmapped INTID. */
	uint8_t instance_id;
	uint8_t channel;
};

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) <= UINT8_MAX, "Too many MIP instances");

/* clang-format off */
DT_INST_FOREACH_STATUS_OKAY(MIP_ENTRY_ASSERTS)

static const struct mip_intid_route mip_routes_by_intid[CONFIG_NUM_IRQS] = {
	DT_INST_FOREACH_STATUS_OKAY(MIP_INTID_ROUTES)
};

static const struct device *const
	mip_devices_by_dt_instance[DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT)] = {
		DT_INST_FOREACH_STATUS_OKAY(MIP_INSTANCE_DEVICE)
};

static struct k_spinlock soc_irq_lock;

#if defined(CONFIG_RP1_IRQ)
BUILD_ASSERT(DT_MAP_LEN(BCM2712_RP1_IRQ_NODE, interrupt_map) > 0,
	     "RP1 requires an interrupt-map");
BUILD_ASSERT(!DT_NODE_HAS_COMPAT(BCM2712_RP1_PCIE_NODE, brcm_brcmstb_pcie) ||
		     DT_NODE_HAS_PROP(BCM2712_RP1_PCIE_NODE, msi_parent),
	     "BRCMSTB interrupt routing requires msi-parent");
BUILD_ASSERT(!DT_NODE_HAS_COMPAT(BCM2712_RP1_PCIE_NODE, brcm_brcmstb_pcie) ||
		     DT_SAME_NODE(DT_PROP_OR(BCM2712_RP1_PCIE_NODE, msi_parent,
					     BCM2712_RP1_MIP_NODE),
				  BCM2712_RP1_MIP_NODE),
	     "BRCMSTB and RP1 must use the same MSI parent");
DT_FOREACH_MAP_ENTRY(BCM2712_RP1_IRQ_NODE, interrupt_map, RP1_ASSERT_ENTRY)

/* Store RP1 local line plus one indexed by MIP channel; zero means no RP1 source. */
static const uint8_t rp1_line_by_channel[BCM2712_MIP_MAX_CHANNELS] = {
	DT_FOREACH_MAP_ENTRY(BCM2712_RP1_IRQ_NODE, interrupt_map, RP1_CHANNEL_LINE_ENTRY)
};

static const struct device *const rp1_parent_mip = DEVICE_DT_GET_OR_NULL(BCM2712_RP1_MIP_NODE);
static const struct device *const rp1_dev = DEVICE_DT_GET(BCM2712_RP1_IRQ_NODE);
#endif /* CONFIG_RP1_IRQ */

static inline void __attribute__((unused)) soc_irq_validate_unique(unsigned int val)
{
	MIP_INTID_VALIDATE(val)
	DT_INST_FOREACH_STATUS_OKAY(MIP_CHANNEL_CASES)
}
/* clang-format on */

static const struct mip_intid_route *mip_route_lookup(unsigned int intid)
{
	if ((intid >= ARRAY_SIZE(mip_routes_by_intid)) ||
	    (mip_routes_by_intid[intid].instance_id == 0U)) {
		return NULL;
	}

	return &mip_routes_by_intid[intid];
}

static enum irq_route_state irq_route_lookup(unsigned int intid, struct irq_route *route)
{
	const struct mip_intid_route *mip_route = mip_route_lookup(intid);

	if (mip_route == NULL) {
		return IRQ_ROUTE_NONE;
	}

	route->mip = mip_devices_by_dt_instance[mip_route->instance_id - 1U];
	route->channel = mip_route->channel;
	route->has_source = false;
	if (!device_is_ready(route->mip)) {
		return IRQ_ROUTE_INVALID;
	}

#if defined(CONFIG_RP1_IRQ)
	if ((route->mip == rp1_parent_mip) && (route->channel < ARRAY_SIZE(rp1_line_by_channel))) {
		uint8_t entry = rp1_line_by_channel[route->channel];

		if (entry != 0U) {
			if (!device_is_ready(rp1_dev)) {
				return IRQ_ROUTE_INVALID;
			}

			route->has_source = true;
			route->source_line = entry - 1U;
		}
	}
#endif

	return IRQ_ROUTE_READY;
}

void z_soc_irq_enable(unsigned int irq)
{
	struct irq_route route;
	enum irq_route_state state = irq_route_lookup(irq, &route);
	k_spinlock_key_t key;
	bool gic_was_enabled;
	int ret;

	if (state == IRQ_ROUTE_NONE) {
		arm_gic_irq_enable(irq);
		return;
	}

	if (state == IRQ_ROUTE_INVALID) {
		return;
	}

	/* Enable the GIC and MIP before enabling the peripheral source. */
	key = k_spin_lock(&soc_irq_lock);
	gic_was_enabled = arm_gic_irq_is_enabled(irq);
	arm_gic_irq_enable(irq);
	ret = msi_proxy_enable(route.mip, route.channel);
	if (ret == 0) {
		if (route.has_source) {
			rp1_irq_enable(rp1_dev, route.source_line);
		}
	} else {
		if (!gic_was_enabled) {
			arm_gic_irq_disable(irq);
		}
	}
	k_spin_unlock(&soc_irq_lock, key);

	if (ret != 0) {
		LOG_ERR("Failed to enable MSI proxy channel %u: %d", route.channel, ret);
	}
}

void z_soc_irq_disable(unsigned int irq)
{
	struct irq_route route;
	enum irq_route_state state = irq_route_lookup(irq, &route);
	k_spinlock_key_t key;

	if (state == IRQ_ROUTE_NONE) {
		arm_gic_irq_disable(irq);
		return;
	}

	if (state == IRQ_ROUTE_INVALID) {
		return;
	}

	/* Disable the peripheral source before disabling the MIP and GIC. */
	key = k_spin_lock(&soc_irq_lock);
	if (route.has_source) {
		rp1_irq_disable(rp1_dev, route.source_line);
	}
	msi_proxy_disable(route.mip, route.channel);
	arm_gic_irq_disable(irq);
	k_spin_unlock(&soc_irq_lock, key);
}

int z_soc_irq_is_enabled(unsigned int irq)
{
	struct irq_route route;
	enum irq_route_state state = irq_route_lookup(irq, &route);
	k_spinlock_key_t key;
	int enabled = 0;

	if (state == IRQ_ROUTE_INVALID) {
		return 0;
	}

	if (state == IRQ_ROUTE_NONE) {
		return arm_gic_irq_is_enabled(irq);
	}

	key = k_spin_lock(&soc_irq_lock);
	if ((!route.has_source || (rp1_irq_is_enabled(rp1_dev, route.source_line) != 0)) &&
	    arm_gic_irq_is_enabled(irq)) {
		enabled = 1;
	}
	k_spin_unlock(&soc_irq_lock, key);

	return enabled;
}

void z_soc_irq_priority_set(unsigned int irq, unsigned int prio, unsigned int flags)
{
	/* The static MIP map defines the trigger type before the devices are ready. */
	if (mip_route_lookup(irq) != NULL) {
		flags = IRQ_TYPE_EDGE;
	}

	arm_gic_irq_set_priority(irq, prio, flags);
}

void z_soc_irq_eoi(unsigned int irq)
{
	unsigned int intid = irq & BCM2712_GIC_INTID_MASK;
	struct irq_route route;

	if ((irq_route_lookup(intid, &route) == IRQ_ROUTE_READY) && route.has_source) {
		rp1_irq_eoi(rp1_dev, route.source_line);
	}

	arm_gic_eoi(irq);
}
