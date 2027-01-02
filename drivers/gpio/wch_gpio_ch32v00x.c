/*
 * Copyright (c) 2024 Michael Hope
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/drivers/interrupt_controller/wch_exti.h>
#include <zephyr/dt-bindings/gpio/gpio.h>
#include <zephyr/irq.h>
#include <zephyr/sys/util.h>

#include <errno.h>
#include <hal_ch32fun.h>

#define DT_DRV_COMPAT wch_gpio

#define GPIO_CH32V00X_CFGLR_MASK 0x0FU

#if defined(CONFIG_SOC_CH32X035)
/*
 * The CH32X035 GPIO ports have 24 pins. CFGLR/CFGHR cover pins 0-15, CFGXR
 * covers pins 16-23, and the mode field shift is 4 * (pin % 8) in all three
 * registers. BSHR and BCR cover pins 0-15 while BSXR covers pins 16-23 with
 * the set field in bits 7:0 and the reset field in bits 23:16.
 */
static void gpio_ch32v00x_set_mode(GPIO_TypeDef *regs, gpio_pin_t pin, uint32_t cnf_mode)
{
	volatile uint32_t *reg;
	uint32_t shift = 4 * (pin % 8);

	if (pin < 8) {
		reg = &regs->CFGLR;
	} else if (pin < 16) {
		reg = &regs->CFGHR;
	} else {
		reg = &regs->CFGXR;
	}

	*reg = (*reg & ~(GPIO_CH32V00X_CFGLR_MASK << shift)) | (cnf_mode << shift);
}

static void gpio_ch32v00x_write_pins(GPIO_TypeDef *regs, uint32_t set, uint32_t reset)
{
	/*
	 * BSHR sets pins 0-15 in bits 15:0 and resets them in bits 31:16. Mask
	 * the pins 16-23 part of the mask out: bits 16-23 of the set field
	 * would spill into the reset field and reset pins 0-7.
	 */
	regs->BSHR = (set & 0xFFFFU) | ((reset & 0xFFFFU) << 16);

	/* BSXR sets pins 16-23 in bits 7:0 and resets them in bits 23:16. */

	regs->BSXR = (set >> 16) | ((reset >> 16) << 16);
}
#else
static void gpio_ch32v00x_set_mode(GPIO_TypeDef *regs, gpio_pin_t pin, uint32_t cnf_mode)
{
	if (pin < 8) {
		regs->CFGLR = (regs->CFGLR & ~(GPIO_CH32V00X_CFGLR_MASK << (4 * pin))) |
			      (cnf_mode << (4 * pin));
	} else {
		regs->CFGHR = (regs->CFGHR & ~(GPIO_CH32V00X_CFGLR_MASK << ((pin - 8) * 4))) |
			      (cnf_mode << ((pin - 8) * 4));
	}
}

static void gpio_ch32v00x_write_pins(GPIO_TypeDef *regs, uint32_t set, uint32_t reset)
{
	regs->BSHR = set | (reset << 16);
}
#endif

#if defined(CONFIG_SOC_SERIES_CH32H41X)
#define GPIO_CH32V00X_OUT_PP GPIO_CFGLR_OUT_PP
#define GPIO_CH32V00X_OUT_OD GPIO_CFGLR_OUT_OD

static void gpio_ch32v00x_set_output_speed(GPIO_TypeDef *regs, gpio_pin_t pin)
{
	uint32_t speed_shift = pin * 2U;

	regs->SPEED = (regs->SPEED & ~(0x3U << speed_shift)) |
		      ((uint32_t)GPIO_Speed_50MHz << speed_shift);
}
#else
#define GPIO_CH32V00X_OUT_PP GPIO_CFGLR_OUT_50Mhz_PP
#define GPIO_CH32V00X_OUT_OD GPIO_CFGLR_OUT_50Mhz_OD

static void gpio_ch32v00x_set_output_speed(GPIO_TypeDef *regs, gpio_pin_t pin)
{
	ARG_UNUSED(regs);
	ARG_UNUSED(pin);
}
#endif

struct gpio_ch32v00x_config {
	struct gpio_driver_config common;
	GPIO_TypeDef *regs;
	const struct device *clock_dev;
	uint8_t clock_id;
};

struct gpio_ch32v00x_data {
	struct gpio_driver_data common;
	sys_slist_t callbacks;
};

#if defined(CONFIG_SOC_CH32X035)
static bool gpio_ch32x035_supports_pull_down(const struct gpio_ch32v00x_config *config,
					     gpio_pin_t pin)
{
	uintptr_t port = (uintptr_t)config->regs;

	if (port == DT_REG_ADDR(DT_NODELABEL(gpioa))) {
		return pin < 16;
	}
	if (port == DT_REG_ADDR(DT_NODELABEL(gpioc))) {
		return pin >= 16 && pin <= 17;
	}

	return false;
}
#endif

static int gpio_ch32v00x_configure(const struct device *dev, gpio_pin_t pin, gpio_flags_t flags)
{
	const struct gpio_ch32v00x_config *config = dev->config;
	GPIO_TypeDef *regs = config->regs;
	uint32_t cnf_mode;
	uint32_t set = 0;
	uint32_t reset = 0;

	if (flags == GPIO_DISCONNECTED) {
		cnf_mode = GPIO_CFGLR_IN_FLOAT;
	} else if ((flags & GPIO_OUTPUT) != 0) {
		if ((flags & (GPIO_PULL_UP | GPIO_PULL_DOWN)) != 0) {
			/* Chip does not support pulls */
			return -ENOTSUP;
		}
		switch (flags & (GPIO_PUSH_PULL | GPIO_OPEN_SOURCE | GPIO_OPEN_DRAIN)) {
		case GPIO_PUSH_PULL:
			/* Note that the actual slew rate depends on the SOC */
			cnf_mode = GPIO_CH32V00X_OUT_PP;
			break;
		case GPIO_OPEN_DRAIN:
			if (IS_ENABLED(CONFIG_SOC_CH32X035)) {
				/*
				 * The CH32X035 has no open drain output
				 * configuration: only the general purpose and
				 * alternate function push-pull modes are
				 * defined (RM 8.3.1.1).
				 */
				return -ENOTSUP;
			}
			cnf_mode = GPIO_CH32V00X_OUT_OD;
			break;
		case GPIO_OPEN_SOURCE:
			return -ENOTSUP;
		default:
			return -EINVAL;
		}
		gpio_ch32v00x_set_output_speed(regs, pin);
		if ((flags & GPIO_OUTPUT_INIT_HIGH) != 0) {
			set = BIT(pin);
		} else if ((flags & GPIO_OUTPUT_INIT_LOW) != 0) {
			reset = BIT(pin);
		}
	} else if ((flags & GPIO_INPUT) != 0) {
		switch (flags & (GPIO_PULL_UP | GPIO_PULL_DOWN)) {
		case 0:
			cnf_mode = GPIO_CFGLR_IN_FLOAT;
			break;
		case GPIO_PULL_UP:
			cnf_mode = GPIO_CFGLR_IN_PUPD;
			/* Set the ODR to enable the pull up */
			set = BIT(pin);
			break;
		case GPIO_PULL_DOWN:
#if defined(CONFIG_SOC_CH32X035)
			if (!gpio_ch32x035_supports_pull_down(config, pin)) {
				return -ENOTSUP;
			}
#endif
			cnf_mode = GPIO_CFGLR_IN_PUPD;
			/* Reset the ODR to enable the pull down */
			reset = BIT(pin);
			break;
		default:
			return -EINVAL;
		}
	} else {
		return -EINVAL;
	}

	gpio_ch32v00x_set_mode(regs, pin, cnf_mode);
	gpio_ch32v00x_write_pins(regs, set, reset);

	return 0;
}

static int gpio_ch32v00x_port_get_raw(const struct device *dev, uint32_t *value)
{
	const struct gpio_ch32v00x_config *config = dev->config;

	*value = config->regs->INDR;

	return 0;
}

static int gpio_ch32v00x_port_set_masked_raw(const struct device *dev, uint32_t mask,
					     uint32_t value)
{
	const struct gpio_ch32v00x_config *config = dev->config;

	gpio_ch32v00x_write_pins(config->regs, value & mask, ~value & mask);

	return 0;
}

static int gpio_ch32v00x_port_set_bits_raw(const struct device *dev, uint32_t pins)
{
	const struct gpio_ch32v00x_config *config = dev->config;

	gpio_ch32v00x_write_pins(config->regs, pins, 0);

	return 0;
}

static int gpio_ch32v00x_port_clear_bits_raw(const struct device *dev, uint32_t pins)
{
	const struct gpio_ch32v00x_config *config = dev->config;

	gpio_ch32v00x_write_pins(config->regs, 0, pins);

	return 0;
}

static int gpio_ch32v00x_port_toggle_bits(const struct device *dev, uint32_t pins)
{
	const struct gpio_ch32v00x_config *config = dev->config;
	GPIO_TypeDef *regs = config->regs;
	uint32_t current = regs->OUTDR;

	gpio_ch32v00x_write_pins(regs, ~current & pins, current & pins);

	return 0;
}

#if defined(CONFIG_GPIO_WCH_GPIO_INTERRUPTS)

static void gpio_ch32v00x_isr(uint8_t line, void *user)
{
	const struct device *dev = user;
	struct gpio_ch32v00x_data *data = dev->data;

	gpio_fire_callbacks(&data->callbacks, dev, BIT(line));
}

static int gpio_ch32v00x_configure_exti(const struct device *dev, gpio_pin_t pin)
{
	const struct gpio_ch32v00x_config *config = dev->config;
	AFIO_TypeDef *afio = (AFIO_TypeDef *)DT_REG_ADDR(DT_NODELABEL(pinctrl));
	uint8_t port_id;
	uint8_t cr_id;
	uint8_t bit0;

	/* Convert the device into a port ID by checking the address */
	switch ((uintptr_t)config->regs) {
	case DT_REG_ADDR(DT_NODELABEL(gpioa)):
		port_id = 0;
		break;
#if DT_NODE_EXISTS(DT_NODELABEL(gpiob))
	case DT_REG_ADDR(DT_NODELABEL(gpiob)):
		port_id = 1;
		break;
#endif
#if DT_NODE_EXISTS(DT_NODELABEL(gpioc))
	case DT_REG_ADDR(DT_NODELABEL(gpioc)):
		port_id = 2;
		break;
#endif
#if DT_NODE_EXISTS(DT_NODELABEL(gpiod))
	case DT_REG_ADDR(DT_NODELABEL(gpiod)):
		port_id = 3;
		break;
#endif
#if DT_NODE_EXISTS(DT_NODELABEL(gpioe))
	case DT_REG_ADDR(DT_NODELABEL(gpioe)):
		port_id = 4;
		break;
#endif
	default:
		return -EINVAL;
	}

#if defined(AFIO_EXTICR2_EXTI16)
	/*
	 * CH32X035 style with two registers, 2 bits per line, and lines 0-15 in
	 * EXTICR1 and 16-23 in EXTICR2.
	 */
	BUILD_ASSERT(AFIO_EXTICR1_EXTI0 == 0x03);
	BUILD_ASSERT(AFIO_EXTICR2_EXTI16 == 0x03);

	(void)cr_id;
	if (pin < 16) {
		bit0 = pin << 1;
		afio->EXTICR1 = (afio->EXTICR1 & ~(AFIO_EXTICR1_EXTI0 << bit0)) | (port_id << bit0);
	} else {
		bit0 = (pin - 16) << 1;
		afio->EXTICR2 = (afio->EXTICR2 & ~(AFIO_EXTICR2_EXTI16 << bit0)) |
			(port_id << bit0);
	}
#elif defined(AFIO_EXTICR_EXTI0)
	/* CH32V003 style with one register with 2 bits per map. */
	BUILD_ASSERT(AFIO_EXTICR_EXTI0 == 0x03);

	(void)cr_id;
	bit0 = pin << 1;
	afio->EXTICR = (afio->EXTICR & ~(AFIO_EXTICR_EXTI0 << bit0)) | (port_id << bit0);
#elif defined(AFIO_EXTICR1_EXTI0)
	/*
	 * CH32V20x style with multiple registers with 4 pins per register and 4 bits per
	 * map.
	 */
	BUILD_ASSERT(AFIO_EXTICR1_EXTI0 == 0x0F);
	BUILD_ASSERT(ARRAY_SIZE(afio->EXTICR) == 4);

	cr_id = pin / 4;
	bit0 = (pin % 4) * 4;
	afio->EXTICR[cr_id] =
		(afio->EXTICR[cr_id] & ~(AFIO_EXTICR1_EXTI0 << bit0)) | (port_id << bit0);
#else
#error Unrecognised EXTICR format
#endif

	return 0;
}

static int gpio_ch32v00x_pin_interrupt_configure(const struct device *dev, gpio_pin_t pin,
						 enum gpio_int_mode mode,
						 enum gpio_int_trig trigger)
{
	int err;

	switch (mode) {
	case GPIO_INT_MODE_DISABLED:
		wch_exti_disable(pin);
		err = wch_exti_configure(pin, NULL, NULL);
		break;
	case GPIO_INT_MODE_EDGE:
		err = wch_exti_configure(pin, gpio_ch32v00x_isr, (void *)dev);
		if (err != 0) {
			break;
		}

		err = gpio_ch32v00x_configure_exti(dev, pin);
		if (err != 0) {
			break;
		}

		switch (trigger) {
		case GPIO_INT_TRIG_LOW:
			wch_exti_set_trigger(pin, WCH_EXTI_TRIGGER_FALLING_EDGE);
			break;
		case GPIO_INT_TRIG_HIGH:
			wch_exti_set_trigger(pin, WCH_EXTI_TRIGGER_RISING_EDGE);
			break;
		case GPIO_INT_TRIG_BOTH:
			wch_exti_set_trigger(pin, WCH_EXTI_TRIGGER_FALLING_EDGE |
							  WCH_EXTI_TRIGGER_RISING_EDGE);
			break;
		default:
			return -ENOTSUP;
		}

		wch_exti_enable(pin);
		break;
	default:
		return -ENOTSUP;
	}

	return err;
}

static int gpio_ch32v00x_manage_callback(const struct device *dev, struct gpio_callback *callback,
					 bool set)
{
	struct gpio_ch32v00x_data *data = dev->data;

	return gpio_manage_callback(&data->callbacks, callback, set);
}

#endif /* CONFIG_GPIO_WCH_GPIO_INTERRUPTS */

static DEVICE_API(gpio, gpio_ch32v00x_driver_api) = {
	.pin_configure = gpio_ch32v00x_configure,
	.port_get_raw = gpio_ch32v00x_port_get_raw,
	.port_set_masked_raw = gpio_ch32v00x_port_set_masked_raw,
	.port_set_bits_raw = gpio_ch32v00x_port_set_bits_raw,
	.port_clear_bits_raw = gpio_ch32v00x_port_clear_bits_raw,
	.port_toggle_bits = gpio_ch32v00x_port_toggle_bits,
#if defined(CONFIG_GPIO_WCH_GPIO_INTERRUPTS)
	.pin_interrupt_configure = gpio_ch32v00x_pin_interrupt_configure,
	.manage_callback = gpio_ch32v00x_manage_callback,
#endif
};

static int gpio_ch32v00x_init(const struct device *dev)
{
	const struct gpio_ch32v00x_config *config = dev->config;

	clock_control_on(config->clock_dev, (clock_control_subsys_t *)(uintptr_t)config->clock_id);

	return 0;
}

#define GPIO_CH32V00X_INIT(idx)                                                                    \
	static const struct gpio_ch32v00x_config gpio_ch32v00x_##idx##_config = {                  \
		.common = GPIO_COMMON_CONFIG_FROM_DT_INST(idx),                                    \
		.regs = (GPIO_TypeDef *)DT_INST_REG_ADDR(idx),                                     \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(idx)),                              \
		.clock_id = DT_INST_CLOCKS_CELL(idx, id),                                          \
	};                                                                                         \
                                                                                                   \
	static struct gpio_ch32v00x_data gpio_ch32v00x_##idx##_data;                               \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(idx, gpio_ch32v00x_init, NULL, &gpio_ch32v00x_##idx##_data,          \
			      &gpio_ch32v00x_##idx##_config, PRE_KERNEL_1,                         \
			      CONFIG_GPIO_INIT_PRIORITY, &gpio_ch32v00x_driver_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_CH32V00X_INIT)
