/*
 * Copyright (c) 2018 Zilogic Systems.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_stellaris_gpio

#include <errno.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <soc.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/drivers/gpio/gpio_utils.h>

typedef void (*config_func_t)(const struct device *dev);

struct gpio_stellaris_config {
	/* gpio_driver_config needs to be first */
	struct gpio_driver_config common;
	uint32_t base;
	config_func_t config_func;
};

struct gpio_stellaris_runtime {
	/* gpio_driver_data needs to be first */
	struct gpio_driver_data common;
	sys_slist_t cb;
	/* Serializes pin_configure, pin_interrupt_configure and port_toggle_bits */
	struct k_spinlock lock;
	/* Pins with an edge or level set up, the only ones GPIO_INT_MODE_ENABLE_ONLY unmasks */
	gpio_port_pins_t sensed;
};

#define GPIO_REG_ADDR(base, offset) ((base) + (offset))

#define GPIO_DATA_OFFSET 0x000U
#define GPIO_DIR_OFFSET  0x400U
#define GPIO_ODR_OFFSET  0x50CU
#define GPIO_PUR_OFFSET  0x510U
#define GPIO_PDR_OFFSET  0x514U
#define GPIO_DEN_OFFSET  0x51CU
#define GPIO_IS_OFFSET   0x404U
#define GPIO_IBE_OFFSET  0x408U
#define GPIO_IEV_OFFSET  0x40CU
#define GPIO_IM_OFFSET   0x410U
#define GPIO_MIS_OFFSET  0x418U
#define GPIO_ICR_OFFSET  0x41CU

/* A port has at most eight pins, GPIODATA bits 7:0 */
#define GPIO_PORT_PINS_MASK 0xFFU

/*
 * GPIODATA is address-masked: address bits [9:2] select the pins a read or write touches.
 * Wider masks from the GPIO API are cut to bits 7:0 to stay inside GPIODATA.
 */
static inline mm_reg_t gpio_stellaris_data_addr(uint32_t base, uint32_t pins)
{
	return (mm_reg_t)(base + GPIO_DATA_OFFSET + ((pins & GPIO_PORT_PINS_MASK) << 2));
}

static void gpio_stellaris_isr(const struct device *dev)
{
	const struct gpio_stellaris_config * const cfg = dev->config;
	struct gpio_stellaris_runtime *context = dev->data;
	uint32_t base = cfg->base;
	uint32_t int_stat = sys_read32(GPIO_REG_ADDR(base, GPIO_MIS_OFFSET));

	/* Cleared first, so a new edge on a pin being handled raises another interrupt */
	sys_write32(int_stat, GPIO_REG_ADDR(base, GPIO_ICR_OFFSET));

	gpio_fire_callbacks(&context->cb, dev, int_stat);
}

static int gpio_stellaris_configure(const struct device *dev,
				    gpio_pin_t pin, gpio_flags_t flags)
{
	const struct gpio_stellaris_config *cfg = dev->config;
	struct gpio_stellaris_runtime *context = dev->data;
	uint32_t base = cfg->base;
	k_spinlock_key_t key;

	/* Stellaris and Tiva GPIO have open drain but no open source */
	if (((flags & GPIO_SINGLE_ENDED) != 0) && ((flags & GPIO_LINE_OPEN_DRAIN) == 0)) {
		return -ENOTSUP;
	}

	/* Check for pin availability */
	if (!gpio_port_pin_is_supported(cfg->common.port_pin_mask, pin)) {
		return -EINVAL;
	}

	key = k_spin_lock(&context->lock);

	/* Setting a GPIOPUR bit clears the GPIOPDR bit and the other way round */
	if ((flags & GPIO_PULL_UP) != 0) {
		sys_set_bit(GPIO_REG_ADDR(base, GPIO_PUR_OFFSET), pin);
	} else if ((flags & GPIO_PULL_DOWN) != 0) {
		sys_set_bit(GPIO_REG_ADDR(base, GPIO_PDR_OFFSET), pin);
	} else {
		sys_clear_bit(GPIO_REG_ADDR(base, GPIO_PUR_OFFSET), pin);
		sys_clear_bit(GPIO_REG_ADDR(base, GPIO_PDR_OFFSET), pin);
	}

	/* Set before GPIODIR, so a pin turned into an open-drain output never drives high */
	if ((flags & GPIO_SINGLE_ENDED) != 0) {
		sys_set_bit(GPIO_REG_ADDR(base, GPIO_ODR_OFFSET), pin);
	}

	if ((flags & GPIO_OUTPUT) != 0) {
		mm_reg_t mask_addr;

		/*
		 * A level written to GPIODATA while GPIODIR has the pin as an input does not take,
		 * so GPIODIR is set first.
		 */
		sys_set_bit(GPIO_REG_ADDR(base, GPIO_DIR_OFFSET), pin);
		mask_addr = gpio_stellaris_data_addr(base, BIT(pin));
		if ((flags & GPIO_OUTPUT_INIT_HIGH) != 0) {
			sys_write32(BIT(pin), mask_addr);
		} else if ((flags & GPIO_OUTPUT_INIT_LOW) != 0) {
			sys_write32(0, mask_addr);
		}
		/* Pin digital enable */
		sys_set_bit(GPIO_REG_ADDR(base, GPIO_DEN_OFFSET), pin);
	} else if ((flags & GPIO_INPUT) != 0) {
		sys_clear_bit(GPIO_REG_ADDR(base, GPIO_DIR_OFFSET), pin);
		/* Pin digital enable */
		sys_set_bit(GPIO_REG_ADDR(base, GPIO_DEN_OFFSET), pin);
	} else {
		/* Pin digital disable */
		sys_clear_bit(GPIO_REG_ADDR(base, GPIO_DEN_OFFSET), pin);
	}

	/* Cleared after GPIODIR and GPIODEN, so a released open-drain pin never drives high */
	if ((flags & GPIO_SINGLE_ENDED) == 0) {
		sys_clear_bit(GPIO_REG_ADDR(base, GPIO_ODR_OFFSET), pin);
	}

	k_spin_unlock(&context->lock, key);

	return 0;
}

#ifdef CONFIG_GPIO_GET_CONFIG
static int gpio_stellaris_get_config(const struct device *dev,
				 gpio_pin_t pin,
				 gpio_flags_t *out_flags)
{
	const struct gpio_stellaris_config *cfg = dev->config;
	uint32_t base = cfg->base;
	gpio_flags_t flags = 0;
	mm_reg_t mask_addr;

	if (sys_test_bit(GPIO_REG_ADDR(base, GPIO_DEN_OFFSET), pin) == 0) {
		flags = GPIO_DISCONNECTED;
	} else if (sys_test_bit(GPIO_REG_ADDR(base, GPIO_DIR_OFFSET), pin)) {
		mask_addr = gpio_stellaris_data_addr(base, BIT(pin));

		if (sys_test_bit(mask_addr, pin)) {
			flags |= GPIO_OUTPUT_HIGH;
		} else {
			flags |= GPIO_OUTPUT_LOW;
		}
	} else {
		flags = GPIO_INPUT;
	}
	*out_flags = flags;
	return 0;
}
#endif

static int gpio_stellaris_port_get_raw(const struct device *dev,
				       uint32_t *value)
{
	const struct gpio_stellaris_config *cfg = dev->config;
	uint32_t base = cfg->base;

	*value = sys_read32(gpio_stellaris_data_addr(base, GPIO_PORT_PINS_MASK));

	return 0;
}

static int gpio_stellaris_port_set_masked_raw(const struct device *dev,
					      uint32_t mask,
					      uint32_t value)
{
	const struct gpio_stellaris_config *cfg = dev->config;
	uint32_t base = cfg->base;

	sys_write32(value, gpio_stellaris_data_addr(base, mask));

	return 0;
}

static int gpio_stellaris_port_set_bits_raw(const struct device *dev,
					    uint32_t mask)
{
	const struct gpio_stellaris_config *cfg = dev->config;
	uint32_t base = cfg->base;

	sys_write32(mask, gpio_stellaris_data_addr(base, mask));

	return 0;
}

static int gpio_stellaris_port_clear_bits_raw(const struct device *dev,
					      uint32_t mask)
{
	const struct gpio_stellaris_config *cfg = dev->config;
	uint32_t base = cfg->base;

	sys_write32(0, gpio_stellaris_data_addr(base, mask));

	return 0;
}

static int gpio_stellaris_port_toggle_bits(const struct device *dev,
					   uint32_t mask)
{
	const struct gpio_stellaris_config *cfg = dev->config;
	struct gpio_stellaris_runtime *context = dev->data;
	uint32_t base = cfg->base;
	k_spinlock_key_t key;
	uint32_t value;

	/*
	 * Through the masked address, so the other pins of the port are not written, and under
	 * the lock, so a toggle of the same pins between the read and the write is not lost
	 */
	key = k_spin_lock(&context->lock);
	value = sys_read32(gpio_stellaris_data_addr(base, mask));
	sys_write32(value ^ mask, gpio_stellaris_data_addr(base, mask));
	k_spin_unlock(&context->lock, key);

	return 0;
}

/*
 * Sets how the pin's interrupt is sensed, then unmasks it. Writing GPIOIS, GPIOIBE or GPIOIEV
 * can latch a spurious interrupt, so the pin stays masked until its status is cleared.
 */
static void gpio_stellaris_int_setup(uint32_t base, gpio_pin_t pin, enum gpio_int_mode mode,
				     uint32_t edges)
{
	sys_clear_bit(GPIO_REG_ADDR(base, GPIO_IM_OFFSET), pin);

	if (mode == GPIO_INT_MODE_EDGE) {
		sys_clear_bit(GPIO_REG_ADDR(base, GPIO_IS_OFFSET), pin);
	} else {
		sys_set_bit(GPIO_REG_ADDR(base, GPIO_IS_OFFSET), pin);
	}

	if (edges == (GPIO_INT_LOW_0 | GPIO_INT_HIGH_1)) {
		sys_set_bit(GPIO_REG_ADDR(base, GPIO_IBE_OFFSET), pin);
	} else {
		sys_clear_bit(GPIO_REG_ADDR(base, GPIO_IBE_OFFSET), pin);

		if (edges == GPIO_INT_HIGH_1) {
			sys_set_bit(GPIO_REG_ADDR(base, GPIO_IEV_OFFSET), pin);
		} else {
			sys_clear_bit(GPIO_REG_ADDR(base, GPIO_IEV_OFFSET), pin);
		}
	}

	sys_write32(BIT(pin), GPIO_REG_ADDR(base, GPIO_ICR_OFFSET));
	sys_set_bit(GPIO_REG_ADDR(base, GPIO_IM_OFFSET), pin);
}

static int gpio_stellaris_pin_interrupt_configure(const struct device *dev,
						  gpio_pin_t pin,
						  enum gpio_int_mode mode,
						  enum gpio_int_trig trig)
{
	const struct gpio_stellaris_config *cfg = dev->config;
	struct gpio_stellaris_runtime *context = dev->data;
	uint32_t base = cfg->base;
	/* GPIO_INT_WAKEUP does not change how the pin is sensed */
	uint32_t edges = (uint32_t)trig & (GPIO_INT_LOW_0 | GPIO_INT_HIGH_1);
	k_spinlock_key_t key;
	int ret = 0;

	key = k_spin_lock(&context->lock);

	switch (mode) {
	case GPIO_INT_MODE_DISABLED:
		context->sensed &= ~(gpio_port_pins_t)BIT(pin);
		/* A clear GPIOIM bit masks the pin's interrupt */
		sys_clear_bit(GPIO_REG_ADDR(base, GPIO_IM_OFFSET), pin);
		break;
#ifdef CONFIG_GPIO_ENABLE_DISABLE_INTERRUPT
	case GPIO_INT_MODE_DISABLE_ONLY:
		/* Only the mask changes, so an interrupt latched meanwhile fires on ENABLE_ONLY */
		sys_clear_bit(GPIO_REG_ADDR(base, GPIO_IM_OFFSET), pin);
		break;
	case GPIO_INT_MODE_ENABLE_ONLY:
		if ((context->sensed & BIT(pin)) != 0U) {
			sys_set_bit(GPIO_REG_ADDR(base, GPIO_IM_OFFSET), pin);
		}
		break;
#endif /* CONFIG_GPIO_ENABLE_DISABLE_INTERRUPT */
	case GPIO_INT_MODE_EDGE:
	case GPIO_INT_MODE_LEVEL:
		gpio_stellaris_int_setup(base, pin, mode, edges);
		context->sensed |= BIT(pin);
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	k_spin_unlock(&context->lock, key);

	return ret;
}

static int gpio_stellaris_init(const struct device *dev)
{
	const struct gpio_stellaris_config *cfg = dev->config;

	cfg->config_func(dev);
	return 0;
}

static int gpio_stellaris_manage_callback(const struct device *dev,
					  struct gpio_callback *callback,
					  bool set)
{
	struct gpio_stellaris_runtime *context = dev->data;

	gpio_manage_callback(&context->cb, callback, set);

	return 0;
}

static DEVICE_API(gpio, gpio_stellaris_driver_api) = {
	.pin_configure = gpio_stellaris_configure,
#ifdef CONFIG_GPIO_GET_CONFIG
	.pin_get_config = gpio_stellaris_get_config,
#endif
	.port_get_raw = gpio_stellaris_port_get_raw,
	.port_set_masked_raw = gpio_stellaris_port_set_masked_raw,
	.port_set_bits_raw = gpio_stellaris_port_set_bits_raw,
	.port_clear_bits_raw = gpio_stellaris_port_clear_bits_raw,
	.port_toggle_bits = gpio_stellaris_port_toggle_bits,
	.pin_interrupt_configure = gpio_stellaris_pin_interrupt_configure,
	.manage_callback = gpio_stellaris_manage_callback,
};

#define STELLARIS_GPIO_DEVICE(n)							\
	static void port_## n ##_stellaris_config_func(const struct device *dev);		\
											\
	static struct gpio_stellaris_runtime port_## n ##_stellaris_runtime;		\
											\
	static const struct gpio_stellaris_config gpio_stellaris_port_## n ##_config = {\
		.common = GPIO_COMMON_CONFIG_FROM_DT_INST(n),				\
		.base = DT_INST_REG_ADDR(n),			\
		.config_func = port_## n ##_stellaris_config_func,			\
	};										\
											\
	DEVICE_DT_INST_DEFINE(n,							\
			    gpio_stellaris_init,					\
			    NULL,							\
			    &port_## n ##_stellaris_runtime,				\
			    &gpio_stellaris_port_## n ##_config,			\
			    POST_KERNEL, CONFIG_GPIO_INIT_PRIORITY,			\
			    &gpio_stellaris_driver_api);				\
											\
	static void port_## n ##_stellaris_config_func(const struct device *dev)		\
	{										\
		IRQ_CONNECT(DT_INST_IRQN(n),			\
			    DT_INST_IRQ(n, priority),		\
			    gpio_stellaris_isr,						\
			    DEVICE_DT_INST_GET(n), 0);					\
											\
		irq_enable(DT_INST_IRQN(n));			\
	}

DT_INST_FOREACH_STATUS_OKAY(STELLARIS_GPIO_DEVICE)
