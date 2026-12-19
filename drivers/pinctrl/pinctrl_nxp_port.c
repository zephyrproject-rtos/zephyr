/*
 * Copyright 2022-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */


#define DT_DRV_COMPAT nxp_port_pinmux

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <fsl_clock.h>

LOG_MODULE_REGISTER(pinctrl_nxp_port, CONFIG_PINCTRL_LOG_LEVEL);

<<<<<<< HEAD
#define PORT_ADDR_OR_NULL(label) \
	COND_CODE_1(DT_NODE_HAS_STATUS(DT_NODELABEL(label), okay), \
	((PORT_Type *)DT_REG_ADDR(DT_NODELABEL(label))), \
	(NULL))
=======
/* Port register addresses. */
static PORT_Type *const ports[] = {
	(PORT_Type *)DT_REG_ADDR(DT_NODELABEL(porta)),
	(PORT_Type *)DT_REG_ADDR(DT_NODELABEL(portb)),
	(PORT_Type *)DT_REG_ADDR(DT_NODELABEL(portc)),
#if DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) > 3
	(PORT_Type *)DT_REG_ADDR(DT_NODELABEL(portd)),
#endif
#if DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) > 4
	(PORT_Type *)DT_REG_ADDR(DT_NODELABEL(porte)),
#endif
#if DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) > 5
	(PORT_Type *)DT_REG_ADDR(DT_NODELABEL(portf)),
#endif
};
>>>>>>> 2e9bba9fbe7 (drivers: pinctrl: nxp_port: Make ports const and propagate error)

#define PIN(mux) (((mux) & 0xFC00000) >> 22)
#define PORT(mux) (((mux) & 0xF0000000) >> 28)
#define PINCFG(mux) ((mux) & Z_PINCTRL_NXP_PORT_PCR_MASK)

/* Port register addresses. */
static PORT_Type *ports[] = {
	PORT_ADDR_OR_NULL(porta),
	PORT_ADDR_OR_NULL(portb),
	PORT_ADDR_OR_NULL(portc),
	PORT_ADDR_OR_NULL(portd),
	PORT_ADDR_OR_NULL(porte),
	PORT_ADDR_OR_NULL(portf),
};

struct pinctrl_mcux_config {
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
};

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt,
			   uintptr_t reg)
{
	for (uint8_t i = 0; i < pin_cnt; i++) {
		PORT_Type *base = ports[PORT(pins[i])];
		uint8_t pin = PIN(pins[i]);
		uint16_t mux = PINCFG(pins[i]);

		base->PCR[pin] = (base->PCR[pin] & (~Z_PINCTRL_NXP_PORT_PCR_MASK)) | mux;
	}
	return 0;
}

static int pinctrl_mcux_clock_on(const struct device *dev)
{
	const struct pinctrl_mcux_config *config = dev->config;
	int err;

	err = clock_control_on(config->clock_dev, config->clock_subsys);
	if (err) {
		LOG_ERR("failed to enable clock (err %d)", err);
		return -EINVAL;
	}

	return 0;
}

static int pinctrl_mcux_pm_action(const struct device *dev, enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_TURN_ON:
		/*
		 * The pin-mux registers only answer while the block is clocked,
		 * and the gate comes back closed once the domain has been
		 * powered down. Re-open it here: every driver that re-applies
		 * its pinctrl state on the way back up writes through these
		 * registers, and would fault on an unclocked block.
		 */
		return pinctrl_mcux_clock_on(dev);

	case PM_DEVICE_ACTION_RESUME:
	case PM_DEVICE_ACTION_SUSPEND:
	case PM_DEVICE_ACTION_TURN_OFF:
		/*
		 * The pad configuration is state, not activity: it has to hold
		 * for as long as the block is powered, whatever the rest of the
		 * SoC is doing, and it survives on its own once it is powered
		 * back up by TURN_ON.
		 */
		return 0;

	default:
		return -ENOTSUP;
	}
}

static int pinctrl_mcux_init(const struct device *dev)
{
	const struct pinctrl_mcux_config *config = dev->config;
	int err;

	if (!device_is_ready(config->clock_dev)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	/*
	 * Drivers apply their pin state from their own initialisation, and none
	 * of them claims this device first, so the gate has to be open before
	 * any of them runs. Do it here rather than leaving it to TURN_ON: the
	 * block is powered at boot, but a device sitting in a power domain is
	 * only handed TURN_ON once something resumes the domain, which for a
	 * domain that only tracks SoC power states may be much later or never.
	 */
	err = pinctrl_mcux_clock_on(dev);
	if (err) {
<<<<<<< HEAD
=======
		LOG_ERR("failed to enable clock (err %d)", err);
>>>>>>> 2e9bba9fbe7 (drivers: pinctrl: nxp_port: Make ports const and propagate error)
		return err;
	}

	return pm_device_driver_init(dev, pinctrl_mcux_pm_action);
}

#if DT_NODE_HAS_STATUS_OKAY(DT_INST(0, nxp_kinetis_sim))
#define PINCTRL_MCUX_DT_INST_CLOCK_SUBSYS(n) DT_INST_CLOCKS_CELL(n, name)
#elif DT_HAS_COMPAT_STATUS_OKAY(nxp_scg_k4)
#define PINCTRL_MCUX_DT_INST_CLOCK_SUBSYS(n)                                                       \
	(DT_INST_CLOCKS_CELL(n, mrcc_offset) == 0                                                  \
		 ? 0                                                                               \
		 : MAKE_MRCC_REGADDR(MRCC_BASE, DT_INST_CLOCKS_CELL(n, mrcc_offset)))
#else
#define PINCTRL_MCUX_DT_INST_CLOCK_SUBSYS(n)			\
	COND_CODE_1(						\
		DT_PHA_HAS_CELL(DT_DRV_INST(n), clocks, name),	\
		(DT_INST_CLOCKS_CELL(n, name)), (0U))
#endif

#define PINCTRL_MCUX_INIT(n)						\
	static const struct pinctrl_mcux_config pinctrl_mcux_##n##_config = {\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(n)),	\
		.clock_subsys = (clock_control_subsys_t)		\
				PINCTRL_MCUX_DT_INST_CLOCK_SUBSYS(n),	\
	};								\
									\
	PM_DEVICE_DT_INST_DEFINE(n, pinctrl_mcux_pm_action);		\
									\
	DEVICE_DT_INST_DEFINE(n,					\
			    &pinctrl_mcux_init,				\
			    PM_DEVICE_DT_INST_GET(n),			\
			    NULL, &pinctrl_mcux_##n##_config,		\
			    PRE_KERNEL_1,				\
			    CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,	\
			    NULL);

DT_INST_FOREACH_STATUS_OKAY(PINCTRL_MCUX_INIT)
