/*
 * Copyright (c) 2025 Ayush Singh, BeagleBoard.org Foundation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_j7_rti_wdt

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/watchdog.h>
#if defined(CONFIG_ARM_SCMI_CLK_HELPERS)
#include <zephyr/drivers/firmware/scmi/clk.h>
#endif
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <stdint.h>

LOG_MODULE_REGISTER(wdt_ti_rti, CONFIG_WDT_LOG_LEVEL);

#define WDENABLE_KEY 0xa98559daU

#define WDKEY_SEQ0 0xe51a
#define WDKEY_SEQ1 0xa35c

#define WDT_PRELOAD_SHIFT 13

#define WDT_PRELOAD_MAX 0xfff

/* Only the last 6 bits are used */
#define CLEAR_WDSTATUS 0x3f

#define RTIWWDRX_NMI   0xa
#define RTIWWDRX_RESET 0x5

#define RTIGCTRL_HALT_BY_DBG 0
#define RTIGCTRL_RUN_BY_DBG  BIT(15)

#define RTIWWDSIZE_100P  0x5
#define RTIWWDSIZE_50P   0x50
#define RTIWWDSIZE_25P   0x500
#define RTIWWDSIZE_12P5  0x5000
#define RTIWWDSIZE_6P25  0x50000
#define RTIWWDSIZE_3P125 0x500000

#define DEV_CFG(dev)  ((const struct wdt_ti_rti_config *)(dev)->config)
#define DEV_DATA(dev) ((struct wdt_ti_rti_data *)(dev)->data)
#define DEV_REGS(dev) ((struct wdt_ti_rti_regs *)DEVICE_MMIO_GET(dev))

struct wdt_ti_rti_regs {
	/* RTI Global Control Register, offset: 0x00 */
	volatile uint32_t GCTRL;
	uint32_t pad[35];
	/* Digital Watchdog Control Register, offset: 0x90 */
	volatile uint32_t DWDCTRL;
	/* Digital Watchdog Preload Register, offset: 0x94 */
	volatile uint32_t DWDPRLD;
	/* Watchdog Status Register, offset: 0x98 */
	volatile uint32_t WDSTATUS;
	/* Watchdog Key Register, offset: 0x9C */
	volatile uint32_t WDKEY;
	/* Digital Watchdog Down Counter, offset: 0xA0 */
	volatile uint32_t DWDCNTR;
	/* Digital Windowed Watchdog Reaction Control, offset: 0xA4 */
	volatile uint32_t WWDRXNCTRL;
	/* Digital Windowed Watchdog Window Size Control, offset: 0xA8 */
	volatile uint32_t WWDSIZECTRL;
};

struct wdt_ti_rti_data {
	DEVICE_MMIO_RAM;

	wdt_callback_t callback;
	uint64_t freq;
	bool is_setup;
};

struct wdt_ti_rti_config {
	DEVICE_MMIO_ROM;

	const struct device *clk_dev;
	clock_control_subsys_t clk_id;
	uint32_t clk_assigned_id;
	uint32_t clk_parent_id;
	bool has_parent;
	bool nmi_supported;
	bool reset_supported;
	void (*irq_config_func)(void);
};

static int wdt_ti_rti_setup(const struct device *dev, uint8_t options)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	ARG_UNUSED(options);

	struct wdt_ti_rti_data *data = DEV_DATA(dev);
	struct wdt_ti_rti_regs *regs = DEV_REGS(dev);

	if (data->is_setup) {
		return -EBUSY;
	}

	if (options & WDT_OPT_PAUSE_HALTED_BY_DBG) {
		regs->GCTRL = RTIGCTRL_HALT_BY_DBG;
	} else {
		regs->GCTRL = RTIGCTRL_RUN_BY_DBG;
	}

	/* Clear the Watchdog status register before enabling */
	regs->WDSTATUS = CLEAR_WDSTATUS;
	regs->DWDCTRL = WDENABLE_KEY;
	data->is_setup = true;

	return 0;
}

static int wdt_ti_rti_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct wdt_ti_rti_regs *regs = DEV_REGS(dev);

	if (regs->DWDCTRL == WDENABLE_KEY) {
		return -EPERM;
	}

	return -EFAULT;
}

static const uint32_t wdt_ti_rti_window_sizes[] = {
	RTIWWDSIZE_100P, RTIWWDSIZE_50P,  RTIWWDSIZE_25P,
	RTIWWDSIZE_12P5, RTIWWDSIZE_6P25, RTIWWDSIZE_3P125,
};

static int wdt_ti_rti_window_idx(const struct wdt_window window)
{
	if (window.max < window.min || window.max == 0) {
		return -EINVAL;
	}

	for (uint32_t idx = 0; idx < ARRAY_SIZE(wdt_ti_rti_window_sizes); idx++) {
		uint32_t temp = (window.max - window.min) << idx;

		if (temp == window.max) {
			return (int)idx;
		} else if (temp > window.max) {
			break;
		}
	}

	return -EINVAL;
}

static int wdt_ti_rti_timeout(const struct device *dev, const struct wdt_timeout_cfg *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct wdt_ti_rti_config *config = DEV_CFG(dev);
	struct wdt_ti_rti_data *data = DEV_DATA(dev);
	struct wdt_ti_rti_regs *regs = DEV_REGS(dev);
	uint64_t ticks;
	uint64_t period;
	uint64_t open_min;
	uint32_t reaction;
	int idx;

	if (data->is_setup) {
		return -EBUSY;
	}

	idx = wdt_ti_rti_window_idx(cfg->window);
	if (idx < 0) {
		return idx;
	}

	ticks = DIV_ROUND_UP((uint64_t)cfg->window.max * data->freq,
			     (uint64_t)MSEC_PER_SEC << WDT_PRELOAD_SHIFT);
	if (ticks == 0U || ticks > (uint64_t)WDT_PRELOAD_MAX + 1U) {
		return -EINVAL;
	}

	period = (ticks << WDT_PRELOAD_SHIFT) * MSEC_PER_SEC;
	open_min = (uint64_t)cfg->window.min * data->freq;
	while (idx > 0 && (period - (period >> (uint32_t)idx)) > open_min) {
		idx--;
	}

	if (cfg->flags == WDT_FLAG_RESET_SOC) {
		/* Reset mode requested */
		if (!config->reset_supported || cfg->callback != NULL) {
			return -ENOTSUP;
		}
		reaction = RTIWWDRX_RESET;
	} else {
		/* NMI mode requested */
		if (!config->nmi_supported) {
			return -ENOTSUP;
		}
		reaction = RTIWWDRX_NMI;
	}

	data->callback = cfg->callback;
	compiler_barrier();
	regs->WWDRXNCTRL = reaction;
	regs->DWDPRLD = (uint32_t)(ticks - 1U);
	regs->WWDSIZECTRL = wdt_ti_rti_window_sizes[idx];

	return 0;
}

static int wdt_ti_rti_feed(const struct device *dev, int channel_id)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct wdt_ti_rti_regs *regs = DEV_REGS(dev);

	if (channel_id != 0) {
		return -EINVAL;
	}

	regs->WDKEY = WDKEY_SEQ0;
	regs->WDKEY = WDKEY_SEQ1;

	return 0;
}

static int wdt_ti_rti_set_parent(const struct wdt_ti_rti_config *config)
{
#if defined(CONFIG_ARM_SCMI_CLK_HELPERS)
	return scmi_clock_parent_set(config->clk_dev->data, config->clk_assigned_id,
				     config->clk_parent_id);
#else
	ARG_UNUSED(config);

	return -ENOTSUP;
#endif
}

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(interrupts)
static void wdt_ti_rti_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct wdt_ti_rti_data *data = DEV_DATA(dev);
	struct wdt_ti_rti_regs *regs = DEV_REGS(dev);
	volatile uint32_t status = regs->WDSTATUS;
	/* Clear status register before servicing the watchdog */
	regs->WDSTATUS = CLEAR_WDSTATUS;
	if (status & BIT(5) && data->callback) {
		data->callback(dev, 0);
	}
	regs->WDKEY = WDKEY_SEQ0;
	regs->WDKEY = WDKEY_SEQ1;
}
#endif

static int wdt_ti_rti_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct wdt_ti_rti_config *config = DEV_CFG(dev);
	struct wdt_ti_rti_data *data = DEV_DATA(dev);
	struct wdt_ti_rti_regs *regs;
	uint32_t rate;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	regs = DEV_REGS(dev);
	if (!regs) {
		return -EINVAL;
	}

	if (!device_is_ready(config->clk_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->clk_dev);
		return -ENODEV;
	}

	if (config->has_parent) {
		ret = wdt_ti_rti_set_parent(config);
		if (ret != 0) {
			return ret;
		}
	}

	ret = clock_control_get_rate(config->clk_dev, config->clk_id, &rate);
	if (ret != 0) {
		return ret;
	}

	if (rate == 0U) {
		return -EINVAL;
	}

	data->freq = rate;

	if (config->nmi_supported) {
		config->irq_config_func();
	}
	return 0;
}

static DEVICE_API(wdt, wdt_ti_rti_api) = {
	.setup = wdt_ti_rti_setup,
	.disable = wdt_ti_rti_disable,
	.feed = wdt_ti_rti_feed,
	.install_timeout = wdt_ti_rti_timeout,
};

#define WDT_TI_RTI_CLK_ID(i, prop)                                                                 \
	COND_CODE_1(DT_INST_PHA_HAS_CELL(i, prop, name),                                           \
		    ((clock_control_subsys_t)DT_INST_PHA_BY_IDX(i, prop, 0, name)), (NULL))

#define WDT_TI_RTI_CLK_INIT(i)                                                                     \
	.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(i)),                                          \
	.clk_id = WDT_TI_RTI_CLK_ID(i, clocks),                                                    \
	.clk_assigned_id = COND_CODE_1(DT_INST_NODE_HAS_PROP(i, ti_assigned_clocks),               \
				       (DT_INST_PHA_BY_IDX(i, ti_assigned_clocks, 0, name)),       \
				       (0)),                                                       \
	.clk_parent_id = COND_CODE_1(DT_INST_NODE_HAS_PROP(i, ti_assigned_clock_parents),          \
				     (DT_INST_PHA_BY_IDX(i, ti_assigned_clock_parents, 0, name)),  \
				     (0)),                                                         \
	.has_parent = DT_INST_NODE_HAS_PROP(i, ti_assigned_clock_parents),

#define WDT_TI_RTI_CLK_PROP_CHECK(i, prop)                                                         \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(i, prop),                                                 \
		   (BUILD_ASSERT(DT_SAME_NODE(DT_INST_PHANDLE_BY_IDX(i, prop, 0),                  \
					      DT_INST_CLOCKS_CTLR(i)),                             \
				 #prop " must use the clocks controller");))

#define WDT_TI_RTI_CLK_CHECK(i)                                                                    \
	BUILD_ASSERT(DT_INST_PHA_HAS_CELL(i, clocks, name) ||                                      \
		     DT_NODE_HAS_COMPAT(DT_INST_CLOCKS_CTLR(i), fixed_clock),                      \
		     "clocks must be a fixed-clock or have a name cell");                          \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(i, ti_assigned_clock_parents),                            \
		   (BUILD_ASSERT(DT_INST_NODE_HAS_PROP(i, ti_assigned_clocks),                     \
				 "ti,assigned-clock-parents needs ti,assigned-clocks");            \
		    BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_INST_CLOCKS_CTLR(i), arm_scmi_clock),       \
				 "ti,assigned-clock-parents needs an arm,scmi-clock controller");  \
		   ))                                                                              \
	WDT_TI_RTI_CLK_PROP_CHECK(i, ti_assigned_clocks)                                           \
	WDT_TI_RTI_CLK_PROP_CHECK(i, ti_assigned_clock_parents)

#define WDT_TI_RTI_INIT(i)                                                                         \
	WDT_TI_RTI_CLK_CHECK(i)                                                                    \
	static void wdt_ti_rti_irq_config_##i(void)                                                \
	{                                                                                          \
		IF_ENABLED(DT_INST_IRQ_HAS_IDX(i, 0), (						   \
			IRQ_CONNECT(DT_INST_IRQN(i), DT_INST_IRQ(i, priority), wdt_ti_rti_isr,     \
				DEVICE_DT_INST_GET(i),                                             \
				DT_INST_IRQ_OR(i, flags, 0));                                      \
			irq_enable(DT_INST_IRQN(i));                                               \
		));										   \
	};                                                                                         \
	static struct wdt_ti_rti_data wdt_ti_rti_data_##i = {};                                    \
                                                                                                   \
	static const struct wdt_ti_rti_config wdt_ti_rti_config_##i = {                            \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(i)),                                              \
		.nmi_supported = DT_INST_IRQ_HAS_IDX(i, 0),					   \
		.reset_supported = DT_INST_PROP(i, reset_capable),				   \
		.irq_config_func = wdt_ti_rti_irq_config_##i,                                      \
		WDT_TI_RTI_CLK_INIT(i)                                                             \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(i, wdt_ti_rti_init, NULL, &wdt_ti_rti_data_##i,                      \
			      &wdt_ti_rti_config_##i, POST_KERNEL,                                 \
			      CONFIG_WDT_TI_RTI_INIT_PRIORITY, &wdt_ti_rti_api);

DT_INST_FOREACH_STATUS_OKAY(WDT_TI_RTI_INIT)
