/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_gpio

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* The IOX, which holds the registers of all ports */
#define IOX_NODE DT_INST_PARENT(0)

/* Function of a pin, two bits each, eight pins per register and two registers per port */
#define IOX_CRAFSEL(port, pin)    (4U * (2U * (port) + ((pin) / 8U)))
#define IOX_CRAFSEL_MASK(pin)     (0x3U << (2U * ((pin) % 8U)))

/* One of the eight interrupts: the pin that it watches, what it watches for, and its enable */
#define IOX_INTCR(n)              (0x100 + 4U * (n))
#define IOX_INTCR_SEL(port, pin)  (16U * (port) + (pin))
#define IOX_INTCR_MODE_RISE       (0U << 7)
#define IOX_INTCR_MODE_FALL       (1U << 7)
#define IOX_INTCR_MODE_HIGH       (2U << 7)
#define IOX_INTCR_MODE_LOW        (3U << 7)
#define IOX_INTCR_EN              BIT(9)

/* The interrupts that have happened, cleared by a write of one. Interrupt n has bit 7 - n. */
#define IOX_INTFR                 0x120
#define IOX_INTFR_FLAG(n)         BIT(IOX_NUM_INTS - 1U - (n))

/* Output level, output enable, pull-up and input level, one register per port */
#define IOX_GPIOOUT(port)         (0x130 + 4U * (port))
#define IOX_GPIOOE(port)          (0x148 + 4U * (port))
#define IOX_GPIOPU(port)          (0x160 + 4U * (port))
#define IOX_GPIOIN(port)          (0x178 + 4U * (port))

#define IOX_NUM_INTS              8U

struct gpio_bao1x_config {
	/* gpio_driver_config needs to be first */
	struct gpio_driver_config common;
	uint8_t port;
};

struct gpio_bao1x_data {
	/* gpio_driver_data needs to be first */
	struct gpio_driver_data common;
	sys_slist_t callbacks;
};

/* The pin that each of the interrupts of the IOX watches, for a port that is not NULL */
struct gpio_bao1x_int {
	const struct device *port;
	uint8_t pin;
};

DEVICE_MMIO_TOPLEVEL_STATIC(iox, IOX_NODE);

static struct k_spinlock iox_lock;
static struct gpio_bao1x_int iox_ints[IOX_NUM_INTS];

static void iox_update(mm_reg_t reg, uint32_t mask, uint32_t val)
{
	sys_write32((sys_read32(reg) & ~mask) | (val & mask), reg);
}

static int gpio_bao1x_pin_configure(const struct device *dev, gpio_pin_t pin, gpio_flags_t flags)
{
	const struct gpio_bao1x_config *cfg = dev->config;
	mm_reg_t base = DEVICE_MMIO_TOPLEVEL_GET(iox);
	k_spinlock_key_t key;

	/* A pin is push-pull and has a pull-up only */
	if (((flags & GPIO_SINGLE_ENDED) != 0U) || ((flags & GPIO_PULL_DOWN) != 0U)) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&iox_lock);

	if ((flags & GPIO_OUTPUT_INIT_HIGH) != 0U) {
		iox_update(base + IOX_GPIOOUT(cfg->port), BIT(pin), BIT(pin));
	} else if ((flags & GPIO_OUTPUT_INIT_LOW) != 0U) {
		iox_update(base + IOX_GPIOOUT(cfg->port), BIT(pin), 0U);
	} else {
		/* The level stays as it is */
	}

	iox_update(base + IOX_GPIOPU(cfg->port), BIT(pin),
		   ((flags & GPIO_PULL_UP) != 0U) ? BIT(pin) : 0U);
	iox_update(base + IOX_GPIOOE(cfg->port), BIT(pin),
		   ((flags & GPIO_OUTPUT) != 0U) ? BIT(pin) : 0U);

	/* The pin belongs to the GPIO and no longer to an alternate function */
	iox_update(base + IOX_CRAFSEL(cfg->port, pin), IOX_CRAFSEL_MASK(pin), 0U);

	k_spin_unlock(&iox_lock, key);

	return 0;
}

#ifdef CONFIG_GPIO_GET_CONFIG
static int gpio_bao1x_pin_get_config(const struct device *dev, gpio_pin_t pin, gpio_flags_t *flags)
{
	const struct gpio_bao1x_config *cfg = dev->config;
	mm_reg_t base = DEVICE_MMIO_TOPLEVEL_GET(iox);
	gpio_flags_t val;

	if ((sys_read32(base + IOX_GPIOOE(cfg->port)) & BIT(pin)) != 0U) {
		val = ((sys_read32(base + IOX_GPIOOUT(cfg->port)) & BIT(pin)) != 0U)
			      ? GPIO_OUTPUT_HIGH
			      : GPIO_OUTPUT_LOW;
	} else {
		val = GPIO_INPUT;
	}

	if ((sys_read32(base + IOX_GPIOPU(cfg->port)) & BIT(pin)) != 0U) {
		val |= GPIO_PULL_UP;
	}

	*flags = val;

	return 0;
}
#endif /* CONFIG_GPIO_GET_CONFIG */

static int gpio_bao1x_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	const struct gpio_bao1x_config *cfg = dev->config;

	*value = sys_read32(DEVICE_MMIO_TOPLEVEL_GET(iox) + IOX_GPIOIN(cfg->port));

	return 0;
}

static int gpio_bao1x_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
					  gpio_port_value_t value)
{
	const struct gpio_bao1x_config *cfg = dev->config;
	k_spinlock_key_t key = k_spin_lock(&iox_lock);

	iox_update(DEVICE_MMIO_TOPLEVEL_GET(iox) + IOX_GPIOOUT(cfg->port), mask, value);
	k_spin_unlock(&iox_lock, key);

	return 0;
}

static int gpio_bao1x_port_set_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	return gpio_bao1x_port_set_masked_raw(dev, pins, pins);
}

static int gpio_bao1x_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	return gpio_bao1x_port_set_masked_raw(dev, pins, 0U);
}

static int gpio_bao1x_port_toggle_bits(const struct device *dev, gpio_port_pins_t pins)
{
	const struct gpio_bao1x_config *cfg = dev->config;
	mm_reg_t reg = DEVICE_MMIO_TOPLEVEL_GET(iox) + IOX_GPIOOUT(cfg->port);
	k_spinlock_key_t key = k_spin_lock(&iox_lock);

	sys_write32(sys_read32(reg) ^ pins, reg);
	k_spin_unlock(&iox_lock, key);

	return 0;
}

#ifdef CONFIG_GPIO_GET_DIRECTION
static int gpio_bao1x_port_get_direction(const struct device *dev, gpio_port_pins_t map,
					 gpio_port_pins_t *inputs, gpio_port_pins_t *outputs)
{
	const struct gpio_bao1x_config *cfg = dev->config;
	uint32_t oe = sys_read32(DEVICE_MMIO_TOPLEVEL_GET(iox) + IOX_GPIOOE(cfg->port));

	map &= cfg->common.port_pin_mask;

	if (inputs != NULL) {
		*inputs = map & ~oe;
	}

	if (outputs != NULL) {
		*outputs = map & oe;
	}

	return 0;
}
#endif /* CONFIG_GPIO_GET_DIRECTION */

/* Take one of the free interrupts of the IOX for a pin. The lock is held. */
static void gpio_bao1x_int_take(const struct device *dev, gpio_pin_t pin, uint32_t mode)
{
	const struct gpio_bao1x_config *cfg = dev->config;
	mm_reg_t base = DEVICE_MMIO_TOPLEVEL_GET(iox);

	for (uint32_t i = 0; i < IOX_NUM_INTS; i++) {
		if (iox_ints[i].port != NULL) {
			continue;
		}

		iox_ints[i].port = dev;
		iox_ints[i].pin = pin;

		/* What the interrupt saw of the pin that it watched before does not count */
		sys_write32(IOX_INTCR_SEL(cfg->port, pin) | mode, base + IOX_INTCR(i));
		sys_write32(IOX_INTFR_FLAG(i), base + IOX_INTFR);
		sys_write32(IOX_INTCR_SEL(cfg->port, pin) | mode | IOX_INTCR_EN,
			    base + IOX_INTCR(i));
		return;
	}
}

static int gpio_bao1x_pin_interrupt_configure(const struct device *dev, gpio_pin_t pin,
					      enum gpio_int_mode mode, enum gpio_int_trig trig)
{
	mm_reg_t base = DEVICE_MMIO_TOPLEVEL_GET(iox);
	uint32_t needed;
	uint32_t usable = 0;
	k_spinlock_key_t key;

	if (mode == GPIO_INT_MODE_DISABLED) {
		needed = 0U;
	} else if (mode == GPIO_INT_MODE_LEVEL) {
		if (trig == GPIO_INT_TRIG_BOTH) {
			return -ENOTSUP;
		}
		needed = 1U;
	} else if (mode == GPIO_INT_MODE_EDGE) {
		/* An interrupt watches for one edge, so both edges take two */
		needed = (trig == GPIO_INT_TRIG_BOTH) ? 2U : 1U;
	} else {
		return -ENOTSUP;
	}

	key = k_spin_lock(&iox_lock);

	/* The interrupts that are free, with those that the pin gives back */
	for (uint32_t i = 0; i < IOX_NUM_INTS; i++) {
		if ((iox_ints[i].port == NULL) ||
		    ((iox_ints[i].port == dev) && (iox_ints[i].pin == pin))) {
			usable++;
		}
	}

	if (usable < needed) {
		k_spin_unlock(&iox_lock, key);
		return -EBUSY;
	}

	for (uint32_t i = 0; i < IOX_NUM_INTS; i++) {
		if ((iox_ints[i].port == dev) && (iox_ints[i].pin == pin)) {
			sys_write32(0U, base + IOX_INTCR(i));
			sys_write32(IOX_INTFR_FLAG(i), base + IOX_INTFR);
			iox_ints[i].port = NULL;
		}
	}

	if (mode == GPIO_INT_MODE_LEVEL) {
		gpio_bao1x_int_take(dev, pin, (trig == GPIO_INT_TRIG_HIGH) ? IOX_INTCR_MODE_HIGH
									   : IOX_INTCR_MODE_LOW);
	} else if (mode == GPIO_INT_MODE_EDGE) {
		if ((trig & GPIO_INT_TRIG_HIGH) != 0U) {
			gpio_bao1x_int_take(dev, pin, IOX_INTCR_MODE_RISE);
		}
		if ((trig & GPIO_INT_TRIG_LOW) != 0U) {
			gpio_bao1x_int_take(dev, pin, IOX_INTCR_MODE_FALL);
		}
	} else {
		/* The interrupts of the pin are free again */
	}

	k_spin_unlock(&iox_lock, key);

	return 0;
}

static int gpio_bao1x_manage_callback(const struct device *dev, struct gpio_callback *callback,
				      bool set)
{
	struct gpio_bao1x_data *data = dev->data;

	return gpio_manage_callback(&data->callbacks, callback, set);
}

static uint32_t gpio_bao1x_get_pending_int(const struct device *dev)
{
	uint32_t flags = sys_read32(DEVICE_MMIO_TOPLEVEL_GET(iox) + IOX_INTFR);
	uint32_t pending = 0;
	k_spinlock_key_t key = k_spin_lock(&iox_lock);

	for (uint32_t i = 0; i < IOX_NUM_INTS; i++) {
		if (((flags & IOX_INTFR_FLAG(i)) != 0U) && (iox_ints[i].port == dev)) {
			pending |= BIT(iox_ints[i].pin);
		}
	}

	k_spin_unlock(&iox_lock, key);

	return pending;
}

static void gpio_bao1x_isr(const void *arg)
{
	mm_reg_t base = DEVICE_MMIO_TOPLEVEL_GET(iox);
	uint32_t flags;

	ARG_UNUSED(arg);

	/*
	 * A level that lasts sets its flag again at once, so that its interrupt comes
	 * back unless the callback takes the level away or disables the interrupt.
	 */
	flags = sys_read32(base + IOX_INTFR);
	sys_write32(flags, base + IOX_INTFR);

	for (uint32_t i = 0; i < IOX_NUM_INTS; i++) {
		const struct device *port;
		struct gpio_bao1x_data *data;
		k_spinlock_key_t key;
		uint8_t pin;

		if ((flags & IOX_INTFR_FLAG(i)) == 0U) {
			continue;
		}

		key = k_spin_lock(&iox_lock);
		port = iox_ints[i].port;
		pin = iox_ints[i].pin;
		k_spin_unlock(&iox_lock, key);

		if (port != NULL) {
			data = port->data;
			gpio_fire_callbacks(&data->callbacks, port, BIT(pin));
		}
	}
}

static int gpio_bao1x_init(const struct device *dev)
{
	static bool iox_ready;

	ARG_UNUSED(dev);

	/* The ports share the registers and the interrupt of the IOX */
	if (!iox_ready) {
		mm_reg_t base;

		DEVICE_MMIO_TOPLEVEL_MAP(iox, K_MEM_CACHE_NONE);
		base = DEVICE_MMIO_TOPLEVEL_GET(iox);

		for (uint32_t i = 0; i < IOX_NUM_INTS; i++) {
			sys_write32(0U, base + IOX_INTCR(i));
		}
		sys_write32(BIT_MASK(IOX_NUM_INTS), base + IOX_INTFR);

		IRQ_CONNECT(DT_IRQN(IOX_NODE), 0, gpio_bao1x_isr, NULL, 0);
		irq_enable(DT_IRQN(IOX_NODE));

		iox_ready = true;
	}

	return 0;
}

static DEVICE_API(gpio, gpio_bao1x_api) = {
	.pin_configure = gpio_bao1x_pin_configure,
#ifdef CONFIG_GPIO_GET_CONFIG
	.pin_get_config = gpio_bao1x_pin_get_config,
#endif
	.port_get_raw = gpio_bao1x_port_get_raw,
	.port_set_masked_raw = gpio_bao1x_port_set_masked_raw,
	.port_set_bits_raw = gpio_bao1x_port_set_bits_raw,
	.port_clear_bits_raw = gpio_bao1x_port_clear_bits_raw,
	.port_toggle_bits = gpio_bao1x_port_toggle_bits,
	.pin_interrupt_configure = gpio_bao1x_pin_interrupt_configure,
	.manage_callback = gpio_bao1x_manage_callback,
	.get_pending_int = gpio_bao1x_get_pending_int,
#ifdef CONFIG_GPIO_GET_DIRECTION
	.port_get_direction = gpio_bao1x_port_get_direction,
#endif
};

#define GPIO_BAO1X_INIT(n)                                                                 \
	static const struct gpio_bao1x_config gpio_bao1x_config_##n = {                    \
		.common = {.port_pin_mask = GPIO_PORT_PIN_MASK_FROM_DT_INST(n)},           \
		.port = DT_INST_REG_ADDR(n),                                               \
	};                                                                                 \
	static struct gpio_bao1x_data gpio_bao1x_data_##n;                                 \
	DEVICE_DT_INST_DEFINE(n, gpio_bao1x_init, NULL, &gpio_bao1x_data_##n,              \
			      &gpio_bao1x_config_##n, PRE_KERNEL_1,                        \
			      CONFIG_GPIO_INIT_PRIORITY, &gpio_bao1x_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_BAO1X_INIT)
