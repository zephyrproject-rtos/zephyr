/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Microchip Technology Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/can.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>

#include "can_mcan.h"

#define DT_DRV_COMPAT microchip_mcan_g1

LOG_MODULE_REGISTER(can_mchp_mcan_g1, CONFIG_CAN_LOG_LEVEL);

/*
 * Devicetree-driven feature detection across all enabled instances.
 * Evaluates strictly to 0 or 1 so code blocks can be gated via #if.
 */
#define CAN_MCHP_MCAN_G1_OR_WRAPPER(inst, _)    || DT_INST_REG_HAS_NAME(inst, wrapper)
#define CAN_MCHP_MCAN_G1_OR_INT1(inst, _)       || DT_INST_IRQ_HAS_NAME(inst, int1)
#define CAN_MCHP_MCAN_G1_OR_SINGLE_IRQ(inst, _) || !DT_INST_IRQ_HAS_NAME(inst, int1)
#define CAN_MCHP_MCAN_G1_OR_BERR(inst, _)       || DT_INST_IRQ_HAS_NAME(inst, berr)

#define CAN_MCHP_MCAN_G1_HAS_WRAPPER                                                               \
	(0 DT_INST_FOREACH_STATUS_OKAY_VARGS(CAN_MCHP_MCAN_G1_OR_WRAPPER, _))
#define CAN_MCHP_MCAN_G1_HAS_MULTI_IRQ                                                             \
	(0 DT_INST_FOREACH_STATUS_OKAY_VARGS(CAN_MCHP_MCAN_G1_OR_INT1, _))
#define CAN_MCHP_MCAN_G1_HAS_SINGLE_IRQ                                                            \
	(0 DT_INST_FOREACH_STATUS_OKAY_VARGS(CAN_MCHP_MCAN_G1_OR_SINGLE_IRQ, _))
#define CAN_MCHP_MCAN_G1_HAS_BERR_IRQ                                                              \
	(0 DT_INST_FOREACH_STATUS_OKAY_VARGS(CAN_MCHP_MCAN_G1_OR_BERR, _))

#if CAN_MCHP_MCAN_G1_HAS_WRAPPER
/* Wrapper register block offsets and bitfields (wrapper variant only) */
#define CAN_MCHP_MCAN_G1_WRAP_CTRLA    0x00U
#define CAN_MCHP_MCAN_G1_WRAP_CTRLB    0x04U
#define CAN_MCHP_MCAN_G1_WRAP_INTENSET 0x2CU
#define CAN_MCHP_MCAN_G1_WRAP_INTFLAG  0x30U
#define CAN_MCHP_MCAN_G1_WRAP_SYNCBUSY 0x5CU

#define CAN_MCHP_MCAN_G1_WRAP_CTRLA_SWRST     BIT(0)
#define CAN_MCHP_MCAN_G1_WRAP_INT_DBG         BIT(0)
#define CAN_MCHP_MCAN_G1_WRAP_INT_BERR        BIT(1)
#define CAN_MCHP_MCAN_G1_WRAP_SYNC_TIMEOUT_US 1000
#endif /* CAN_MCHP_MCAN_G1_HAS_WRAPPER */

/* Bosch customer register, implemented as MRCFG on core-only variants */
#define CAN_MCHP_MCAN_G1_MRCFG 0x08U

/*
 * CTRLB.OFFSET and MRCFG.OFFSET both sit at bits [23:16], the same bits they
 * supply to the message RAM address, so the address can be masked straight in.
 */
#define CAN_MCHP_MCAN_G1_MRAM_OFFSET_MASK GENMASK(23, 16)

/* Only the 0x20000000 SRAM aperture is reachable by the M_CAN AHB master. */
#define CAN_MCHP_MCAN_G1_MRAM_FIXED_MSB 0x20U
#define CAN_MCHP_MCAN_G1_MRAM_WINDOW    KB(64)

struct can_mchp_mcan_g1_config {
#if CAN_MCHP_MCAN_G1_HAS_WRAPPER
	mm_reg_t wrapper;
#endif
	mm_reg_t base;
	mem_addr_t mram;
	const struct device *clock_dev;
	clock_control_subsys_t mclk_sys;
	clock_control_subsys_t gclk_sys;
	const struct pinctrl_dev_config *pcfg;
	void (*config_irq)(void);
#if CAN_MCHP_MCAN_G1_HAS_BERR_IRQ
	unsigned int berr_irq;
	bool has_berr_irq;
#endif
};

static int can_mchp_mcan_g1_read_reg(const struct device *dev, uint16_t reg, uint32_t *val)
{
	const struct can_mcan_config *mcan_cfg = dev->config;
	const struct can_mchp_mcan_g1_config *cfg = mcan_cfg->custom;

	return can_mcan_sys_read_reg(cfg->base, reg, val);
}

#if CAN_MCHP_MCAN_G1_HAS_MULTI_IRQ
static int can_mchp_mcan_g1_multi_irq_write_reg(const struct device *dev, uint16_t reg,
						uint32_t val)
{
	const struct can_mcan_config *mcan_cfg = dev->config;
	const struct can_mchp_mcan_g1_config *cfg = mcan_cfg->custom;

	return can_mcan_sys_write_reg(cfg->base, reg, val);
}
#endif /* CAN_MCHP_MCAN_G1_HAS_MULTI_IRQ */

#if CAN_MCHP_MCAN_G1_HAS_SINGLE_IRQ
static int can_mchp_mcan_g1_single_irq_write_reg(const struct device *dev, uint16_t reg,
						 uint32_t val)
{
	const struct can_mcan_config *mcan_cfg = dev->config;
	const struct can_mchp_mcan_g1_config *cfg = mcan_cfg->custom;

	if (reg == CAN_MCAN_ILS) {
		/* Route every interrupt source to line 0 */
		val = 0U;
	} else if (reg == CAN_MCAN_ILE) {
		/*
		 * Only line 0 is wired to the CPU;
		 * preserve enable/disable intent and ensure EINT1 isn't used.
		 */
		if ((val & (CAN_MCAN_ILE_EINT0 | CAN_MCAN_ILE_EINT1)) != 0U) {
			val = CAN_MCAN_ILE_EINT0;
		} else {
			val = 0U;
		}
	}

	return can_mcan_sys_write_reg(cfg->base, reg, val);
}

static void can_mchp_mcan_g1_single_irq_isr(const struct device *dev)
{
	can_mcan_line_0_isr(dev);
	can_mcan_line_1_isr(dev);
}
#endif /* CAN_MCHP_MCAN_G1_HAS_SINGLE_IRQ */

static int can_mchp_mcan_g1_read_mram(const struct device *dev, uint16_t offset, void *dst,
				      size_t len)
{
	const struct can_mcan_config *mcan_cfg = dev->config;
	const struct can_mchp_mcan_g1_config *cfg = mcan_cfg->custom;

	/* Order the preceding register read before reading what the core wrote */
	barrier_dsync_fence_full();

	return can_mcan_sys_read_mram(cfg->mram, offset, dst, len);
}

static int can_mchp_mcan_g1_write_mram(const struct device *dev, uint16_t offset, const void *src,
				       size_t len)
{
	const struct can_mcan_config *mcan_cfg = dev->config;
	const struct can_mchp_mcan_g1_config *cfg = mcan_cfg->custom;
	int ret;

	ret = can_mcan_sys_write_mram(cfg->mram, offset, src, len);

	/* Make the element visible to the core before the register write that hands it over */
	barrier_dsync_fence_full();

	return ret;
}

static int can_mchp_mcan_g1_clear_mram(const struct device *dev, uint16_t offset, size_t len)
{
	const struct can_mcan_config *mcan_cfg = dev->config;
	const struct can_mchp_mcan_g1_config *cfg = mcan_cfg->custom;
	int ret;

	ret = can_mcan_sys_clear_mram(cfg->mram, offset, len);

	barrier_dsync_fence_full();

	return ret;
}

static int can_mchp_mcan_g1_get_core_clock(const struct device *dev, uint32_t *rate)
{
	const struct can_mcan_config *mcan_cfg = dev->config;
	const struct can_mchp_mcan_g1_config *cfg = mcan_cfg->custom;

	return clock_control_get_rate(cfg->clock_dev, cfg->gclk_sys, rate);
}

#if CAN_MCHP_MCAN_G1_HAS_BERR_IRQ
static void can_mchp_mcan_g1_berr_isr(const struct device *dev)
{
	const struct can_mcan_config *mcan_cfg = dev->config;
	const struct can_mchp_mcan_g1_config *cfg = mcan_cfg->custom;

	ARG_UNUSED(cfg);

#if CAN_MCHP_MCAN_G1_HAS_WRAPPER
	if (cfg->wrapper != 0U) {
		uint32_t flags = sys_read32(cfg->wrapper + CAN_MCHP_MCAN_G1_WRAP_INTFLAG);

		/* Write one to clear */
		sys_write32(flags, cfg->wrapper + CAN_MCHP_MCAN_G1_WRAP_INTFLAG);

		if ((flags & CAN_MCHP_MCAN_G1_WRAP_INT_BERR) != 0U) {
			LOG_ERR("AHB bus error: the message RAM window is not where the "
				"controller is reading");
		}

		if ((flags & CAN_MCHP_MCAN_G1_WRAP_INT_DBG) != 0U) {
			LOG_DBG("debug message received");
		}
		return;
	}
#endif /* CAN_MCHP_MCAN_G1_HAS_WRAPPER */

	LOG_ERR("AHB bus error: the message RAM window is not where the "
		"controller is reading");
	irq_disable(cfg->berr_irq);
}
#endif /* CAN_MCHP_MCAN_G1_HAS_BERR_IRQ */

#if CAN_MCHP_MCAN_G1_HAS_WRAPPER
static int can_mchp_mcan_g1_reset(const struct can_mchp_mcan_g1_config *cfg)
{
	if (cfg->wrapper == 0U) {
		return 0;
	}

	sys_write32(CAN_MCHP_MCAN_G1_WRAP_CTRLA_SWRST, cfg->wrapper + CAN_MCHP_MCAN_G1_WRAP_CTRLA);

	if (!WAIT_FOR(sys_read32(cfg->wrapper + CAN_MCHP_MCAN_G1_WRAP_SYNCBUSY) == 0U,
		      CAN_MCHP_MCAN_G1_WRAP_SYNC_TIMEOUT_US, k_busy_wait(1))) {
		return -ETIMEDOUT;
	}

	return 0;
}
#endif /* CAN_MCHP_MCAN_G1_HAS_WRAPPER */

/*
 * Point the 64 KiB window the core addresses at the one holding the message RAM.
 * Called with the core in INIT and CCE set, as MRCFG requires.
 */
static int can_mchp_mcan_g1_set_mram_window(const struct can_mchp_mcan_g1_config *cfg)
{
	const uint32_t offset = cfg->mram & CAN_MCHP_MCAN_G1_MRAM_OFFSET_MASK;
	mm_reg_t reg = cfg->base + CAN_MCHP_MCAN_G1_MRCFG;
	uint32_t val;

#if CAN_MCHP_MCAN_G1_HAS_WRAPPER
	if (cfg->wrapper != 0U) {
		reg = cfg->wrapper + CAN_MCHP_MCAN_G1_WRAP_CTRLB;
	}
#endif /* CAN_MCHP_MCAN_G1_HAS_WRAPPER */

	/* Read-modify-write: MRCFG also holds QOS on some devices */
	val = sys_read32(reg) & ~CAN_MCHP_MCAN_G1_MRAM_OFFSET_MASK;
	sys_write32(val | offset, reg);

	/* Devices without an OFFSET field read it back as zero */
	if ((sys_read32(reg) & CAN_MCHP_MCAN_G1_MRAM_OFFSET_MASK) != offset) {
		LOG_ERR("message RAM at 0x%lx needs window offset 0x%02lx, which this "
			"controller cannot select; place it in 0x20000000-0x2000ffff",
			(unsigned long)cfg->mram, (unsigned long)(offset >> 16));
		return -ENOTSUP;
	}

	return 0;
}

static int can_mchp_mcan_g1_init(const struct device *dev)
{
	const struct can_mcan_config *mcan_cfg = dev->config;
	const struct can_mchp_mcan_g1_config *cfg = mcan_cfg->custom;
	uintptr_t mrba = (uintptr_t)cfg->mram & ~(uintptr_t)(CAN_MCHP_MCAN_G1_MRAM_WINDOW - 1U);
	int ret;

	if ((cfg->mram >> 24) != CAN_MCHP_MCAN_G1_MRAM_FIXED_MSB) {
		LOG_ERR("message RAM at 0x%lx is outside the addressable aperture",
			(unsigned long)cfg->mram);
		return -EINVAL;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->mclk_sys);
	if (ret < 0 && ret != -EALREADY) {
		LOG_ERR("failed to enable the bus clock: %d", ret);
		return ret;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->gclk_sys);
	if (ret < 0 && ret != -EALREADY) {
		LOG_ERR("failed to enable the generic clock: %d", ret);
		return ret;
	}

	/*
	 * No peripheral-level reset required for M_CAN core-only variant;
	 * can_mcan_init() puts the core in INIT.
	 */
#if CAN_MCHP_MCAN_G1_HAS_WRAPPER
	ret = can_mchp_mcan_g1_reset(cfg);
	if (ret < 0) {
		LOG_ERR("reset did not complete");
		return ret;
	}
#endif /* CAN_MCHP_MCAN_G1_HAS_WRAPPER */

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("failed to apply pinctrl: %d", ret);
		return ret;
	}

	/* Leaves the core in INIT with CCE set. */
	ret = can_mcan_configure_mram(dev, mrba, cfg->mram);
	if (ret < 0) {
		LOG_ERR("failed to configure the message RAM: %d", ret);
		return ret;
	}

	ret = can_mchp_mcan_g1_set_mram_window(cfg);
	if (ret < 0) {
		LOG_ERR("failed to set message RAM window: %d", ret);
		return ret;
	}

	ret = can_mcan_init(dev);
	if (ret < 0) {
		LOG_ERR("core init failed: %d", ret);
		return ret;
	}

	cfg->config_irq();

#if CAN_MCHP_MCAN_G1_HAS_BERR_IRQ
	if (cfg->has_berr_irq) {
#if CAN_MCHP_MCAN_G1_HAS_WRAPPER
		if (cfg->wrapper != 0U) {
			sys_write32(CAN_MCHP_MCAN_G1_WRAP_INT_BERR,
				    cfg->wrapper + CAN_MCHP_MCAN_G1_WRAP_INTENSET);
		}
#endif /* CAN_MCHP_MCAN_G1_HAS_WRAPPER */
	}
	/*
	 * For core-only variant: m_can core's own interrupt enables (IE / ILE)
	 * are already configured inside can_mcan_init(dev).
	 */
#endif /* CAN_MCHP_MCAN_G1_HAS_BERR_IRQ */

	return 0;
}

static DEVICE_API(can, can_mchp_mcan_g1_driver_api) = {
	.get_capabilities = can_mcan_get_capabilities,
	.start = can_mcan_start,
	.stop = can_mcan_stop,
	.set_mode = can_mcan_set_mode,
	.set_timing = can_mcan_set_timing,
	.send = can_mcan_send,
	.add_rx_filter = can_mcan_add_rx_filter,
	.remove_rx_filter = can_mcan_remove_rx_filter,
	.get_state = can_mcan_get_state,
#ifdef CONFIG_CAN_MANUAL_RECOVERY_MODE
	.recover = can_mcan_recover,
#endif /* CONFIG_CAN_MANUAL_RECOVERY_MODE */
	.get_core_clock = can_mchp_mcan_g1_get_core_clock,
	.get_max_filters = can_mcan_get_max_filters,
	.timing_min = CAN_MCAN_TIMING_MIN_INITIALIZER,
	.timing_max = CAN_MCAN_TIMING_MAX_INITIALIZER,
#ifdef CONFIG_CAN_FD_MODE
	.set_timing_data = can_mcan_set_timing_data,
	.timing_data_min = CAN_MCAN_TIMING_DATA_MIN_INITIALIZER,
	.timing_data_max = CAN_MCAN_TIMING_DATA_MAX_INITIALIZER,
#endif /* CONFIG_CAN_FD_MODE */
};

#if CAN_MCHP_MCAN_G1_HAS_MULTI_IRQ
static const struct can_mcan_ops can_mchp_mcan_g1_multi_irq_ops = {
	.read_reg = can_mchp_mcan_g1_read_reg,
	.write_reg = can_mchp_mcan_g1_multi_irq_write_reg,
	.read_mram = can_mchp_mcan_g1_read_mram,
	.write_mram = can_mchp_mcan_g1_write_mram,
	.clear_mram = can_mchp_mcan_g1_clear_mram,
};
#endif /* CAN_MCHP_MCAN_G1_HAS_MULTI_IRQ */

#if CAN_MCHP_MCAN_G1_HAS_SINGLE_IRQ
static const struct can_mcan_ops can_mchp_mcan_g1_single_irq_ops = {
	.read_reg = can_mchp_mcan_g1_read_reg,
	.write_reg = can_mchp_mcan_g1_single_irq_write_reg,
	.read_mram = can_mchp_mcan_g1_read_mram,
	.write_mram = can_mchp_mcan_g1_write_mram,
	.clear_mram = can_mchp_mcan_g1_clear_mram,
};
#endif /* CAN_MCHP_MCAN_G1_HAS_SINGLE_IRQ */

#define CAN_MCHP_MCAN_G1_IRQ_CONNECT(inst, name, isr)                                              \
	IRQ_CONNECT(DT_INST_IRQ_BY_NAME(inst, name, irq),                                          \
		    DT_INST_IRQ_BY_NAME(inst, name, priority), isr, DEVICE_DT_INST_GET(inst), 0);  \
	irq_enable(DT_INST_IRQ_BY_NAME(inst, name, irq))

#define CAN_MCHP_MCAN_G1_MRAM_SIZE(inst) CAN_MCAN_DT_INST_MRAM_ELEMENTS_SIZE(inst)

/*
 * Aligning the buffer to the next power of two of its size keeps it inside one
 * 64 KiB window, since the M_CAN maximum is well under 64 KiB.
 */
#define CAN_MCHP_MCAN_G1_MRAM_ATTR(inst)                                                           \
	__nocache_noinit __aligned(MAX(4, NHPOT(CAN_MCHP_MCAN_G1_MRAM_SIZE(inst))))

#define CAN_MCHP_MCAN_G1_INST(inst)                                                                \
	CAN_MCAN_DT_INST_BUILD_ASSERT_MRAM_CFG(inst);                                              \
	BUILD_ASSERT(DT_INST_REG_HAS_NAME(inst, m_can),                                            \
		     "the M_CAN core reg entry must be named m_can");                              \
	BUILD_ASSERT(DT_INST_IRQ_HAS_NAME(inst, int0),                                             \
		     "M_CAN instance must define an interrupt named int0");                        \
	BUILD_ASSERT(CAN_MCAN_DT_INST_MRAM_OFFSET(inst) == 0, "mram offset must be 0");            \
	BUILD_ASSERT(CAN_MCHP_MCAN_G1_MRAM_SIZE(inst) <= CAN_MCHP_MCAN_G1_MRAM_WINDOW,             \
		     "message RAM must fit in one 64 KiB window");                                 \
                                                                                                   \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
	CAN_MCAN_DT_INST_CALLBACKS_DEFINE(inst, can_mchp_mcan_g1_cbs_##inst);                      \
	static char CAN_MCHP_MCAN_G1_MRAM_ATTR(inst)                                               \
		can_mchp_mcan_g1_mram_##inst[CAN_MCHP_MCAN_G1_MRAM_SIZE(inst)];                    \
                                                                                                   \
	static void can_mchp_mcan_g1_config_irq_##inst(void)                                       \
	{                                                                                          \
		COND_CODE_1(DT_INST_IRQ_HAS_NAME(inst, int1),                                      \
			    (CAN_MCHP_MCAN_G1_IRQ_CONNECT(inst, int0, can_mcan_line_0_isr);        \
			     CAN_MCHP_MCAN_G1_IRQ_CONNECT(inst, int1, can_mcan_line_1_isr);),      \
			    (CAN_MCHP_MCAN_G1_IRQ_CONNECT(inst, int0,                              \
							  can_mchp_mcan_g1_single_irq_isr);))      \
		IF_ENABLED(DT_INST_IRQ_HAS_NAME(inst, berr),                                       \
			   (CAN_MCHP_MCAN_G1_IRQ_CONNECT(inst, berr, can_mchp_mcan_g1_berr_isr);)) \
	}                                                                                          \
                                                                                                   \
	static const struct can_mchp_mcan_g1_config can_mchp_mcan_g1_cfg_##inst = {                \
		COND_CODE_1(DT_INST_REG_HAS_NAME(inst, wrapper),                                   \
			    (.wrapper = DT_INST_REG_ADDR_BY_NAME(inst, wrapper),), ())             \
		.base = CAN_MCAN_DT_INST_MCAN_ADDR(inst),                                          \
		.mram = (mem_addr_t)POINTER_TO_UINT(&can_mchp_mcan_g1_mram_##inst),                \
		.clock_dev = DEVICE_DT_GET(DT_NODELABEL(clock)),                                   \
		.mclk_sys = (void *)DT_INST_CLOCKS_CELL_BY_NAME(inst, mclk, subsystem),            \
		.gclk_sys = (void *)DT_INST_CLOCKS_CELL_BY_NAME(inst, gclk, subsystem),            \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
		.config_irq = can_mchp_mcan_g1_config_irq_##inst,                                  \
		COND_CODE_1(DT_INST_IRQ_HAS_NAME(inst, berr),                                      \
			    (.has_berr_irq = true,                                                 \
			     .berr_irq = DT_INST_IRQ_BY_NAME(inst, berr, irq),), ())               \
	};                                                                                         \
                                                                                                   \
	static const struct can_mcan_config can_mcan_cfg_##inst =                                  \
		CAN_MCAN_DT_CONFIG_INST_GET(                                                       \
			inst, &can_mchp_mcan_g1_cfg_##inst,                                        \
			COND_CODE_1(DT_INST_IRQ_HAS_NAME(inst, int1),                              \
				    (&can_mchp_mcan_g1_multi_irq_ops),                             \
				    (&can_mchp_mcan_g1_single_irq_ops)),                           \
			&can_mchp_mcan_g1_cbs_##inst);                                             \
                                                                                                   \
	CAN_MCAN_DATA_DEFINE(can_mcan_data_##inst, NULL);                                          \
                                                                                                   \
	CAN_DEVICE_DT_INST_DEFINE(inst, can_mchp_mcan_g1_init, NULL, &can_mcan_data_##inst,        \
				  &can_mcan_cfg_##inst, POST_KERNEL, CONFIG_CAN_INIT_PRIORITY,     \
				  &can_mchp_mcan_g1_driver_api);

DT_INST_FOREACH_STATUS_OKAY(CAN_MCHP_MCAN_G1_INST)
