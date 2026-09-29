/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief Driver for the Infineon Supply Voltage Glitch Sensor (SVGS).
 */

#define DT_DRV_COMPAT infineon_svgs

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/irq.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/misc/svgs_infineon/svgs_infineon.h>

#include <cy_svgs.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(svgs_infineon, CONFIG_SVGS_INFINEON_LOG_LEVEL);

#define SVGS_INFINEON_INTR_ALL                                                                     \
	(CY_SVGS_INTR_UVC_GLITCH | CY_SVGS_INTR_OVC_GLITCH | CY_SVGS_INTR_UVFC_GLITCH |            \
	 CY_SVGS_INTR_NVC_GLITCH | CY_SVGS_INTR_HVC_GLITCH)

/* Safety bound for the enable sequence; the TRM gives no fixed duration. */
#define SVGS_INFINEON_ENABLE_TIMEOUT_US 1000

struct svgs_infineon_config {
	SVGS_Type *base;
	void (*irq_config_func)(const struct device *dev);
};

struct svgs_infineon_data {
	svgs_infineon_callback_t callback;
	void *user_data;
};

static const struct {
	uint32_t hw;
	uint32_t event;
} svgs_infineon_event_map[] = {
	{CY_SVGS_INTR_UVC_GLITCH, SVGS_INFINEON_GLITCH_UVC},
	{CY_SVGS_INTR_OVC_GLITCH, SVGS_INFINEON_GLITCH_OVC},
	{CY_SVGS_INTR_UVFC_GLITCH, SVGS_INFINEON_GLITCH_UVFC},
	{CY_SVGS_INTR_NVC_GLITCH, SVGS_INFINEON_GLITCH_NVC},
	{CY_SVGS_INTR_HVC_GLITCH, SVGS_INFINEON_GLITCH_HVC},
};

static uint32_t svgs_infineon_hw_to_events(uint32_t hw_intr)
{
	uint32_t events = 0U;

	ARRAY_FOR_EACH(svgs_infineon_event_map, i) {
		if ((hw_intr & svgs_infineon_event_map[i].hw) != 0U) {
			events |= svgs_infineon_event_map[i].event;
		}
	}

	return events;
}

static int svgs_infineon_enable(SVGS_Type *base)
{
	const uint32_t seq_mask = CY_SVGS_STATUS_EN_SEQ_ACTIVE | CY_SVGS_STATUS_SVGS_ENABLED;

	Cy_SVGS_Enable(base);

	/* Per the TRM, wait until EN_SEQ_ACTIVE clears and SVGS_ENABLED is set. */
	if (!WAIT_FOR((Cy_SVGS_GetStatus(base) & seq_mask) == CY_SVGS_STATUS_SVGS_ENABLED,
		      SVGS_INFINEON_ENABLE_TIMEOUT_US, k_busy_wait(1))) {
		return -ETIMEDOUT;
	}

	return 0;
}

static void svgs_infineon_isr(const struct device *dev)
{
	const struct svgs_infineon_config *config = dev->config;
	struct svgs_infineon_data *data = dev->data;
	uint32_t hw_intr = Cy_SVGS_GetInterruptStatusMasked(config->base);
	uint32_t events;

	if (hw_intr == 0U) {
		return;
	}

	/* A latched glitch event only clears across a disable/enable cycle. */
	Cy_SVGS_SetInterruptMask(config->base, 0U);
	Cy_SVGS_Disable(config->base);
	Cy_SVGS_ClearInterrupt(config->base, hw_intr);
	if (svgs_infineon_enable(config->base) < 0) {
		LOG_ERR("Re-enable after glitch timed out");
	}
	Cy_SVGS_SetInterruptMask(config->base, SVGS_INFINEON_INTR_ALL);

	events = svgs_infineon_hw_to_events(hw_intr);
	LOG_WRN("Glitch detected, events 0x%02x", events);

	if (data->callback != NULL) {
		data->callback(dev, events, data->user_data);
	}
}

void svgs_infineon_set_callback(const struct device *dev, svgs_infineon_callback_t callback,
				void *user_data)
{
	struct svgs_infineon_data *data = dev->data;
	unsigned int key = irq_lock();

	data->callback = callback;
	data->user_data = user_data;
	irq_unlock(key);
}

#ifdef CONFIG_SVGS_INFINEON_TEST_INJECT
void svgs_infineon_inject_glitch(const struct device *dev, uint32_t glitch_events)
{
	const struct svgs_infineon_config *config = dev->config;
	uint32_t hw_intr = 0U;

	ARRAY_FOR_EACH(svgs_infineon_event_map, i) {
		if ((glitch_events & svgs_infineon_event_map[i].event) != 0U) {
			hw_intr |= svgs_infineon_event_map[i].hw;
		}
	}

	Cy_SVGS_SetInterrupt(config->base, hw_intr);
}
#endif /* CONFIG_SVGS_INFINEON_TEST_INJECT */

static int svgs_infineon_init(const struct device *dev)
{
	const struct svgs_infineon_config *config = dev->config;
	cy_stc_svgs_cmp_cfg_t cmp_cfg;
	int ret;

	Cy_SVGS_GetCmpCfg(config->base, &cmp_cfg);
	if (!cmp_cfg.uvcCfg.enable && !cmp_cfg.ovcCfg.enable && !cmp_cfg.uvfcCfg.enable &&
	    !cmp_cfg.nvcCfg.enable) {
		LOG_WRN("No comparator enabled in SVGS_CMP_CFG_RO, device may be unprovisioned");
	}

	ret = svgs_infineon_enable(config->base);
	if (ret < 0) {
		LOG_ERR("Enable sequence timed out");
		return ret;
	}

	Cy_SVGS_SetInterruptMask(config->base, SVGS_INFINEON_INTR_ALL);
	config->irq_config_func(dev);

	return 0;
}

#define SVGS_INFINEON_INIT(inst)                                                                   \
	static void svgs_infineon_irq_config_##inst(const struct device *dev)                      \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), svgs_infineon_isr,    \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQN(inst));                                                    \
	}                                                                                          \
                                                                                                   \
	static struct svgs_infineon_data svgs_infineon_data_##inst;                                \
                                                                                                   \
	static const struct svgs_infineon_config svgs_infineon_config_##inst = {                   \
		.base = (SVGS_Type *)DT_INST_REG_ADDR(inst),                                       \
		.irq_config_func = svgs_infineon_irq_config_##inst,                                \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, svgs_infineon_init, NULL, &svgs_infineon_data_##inst,          \
			      &svgs_infineon_config_##inst, POST_KERNEL,                          \
			      CONFIG_SVGS_INFINEON_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(SVGS_INFINEON_INIT)
