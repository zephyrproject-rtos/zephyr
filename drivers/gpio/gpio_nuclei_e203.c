/*
 * Copyright (c) 2026 Chingbin Li <liqb365@163.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuclei_e203_gpio

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/gpio/gpio_utils.h>

#define GPIO_REG_BASE(dev) ((uintptr_t)DEVICE_MMIO_NAMED_GET(dev, reg_base))

#define E203_REG_ADDR(base, offset)	\
			((uintptr_t)((base) + (offset)))

#define GPIO_PADDIR_REG_OFFSET (0x00)
#define GPIO_PADIN_REG_OFFSET (0x04)
#define GPIO_PADOUT_REG_OFFSET (0x08)
#define GPIO_INTEN_REG_OFFSET  (0x0c)
#define GPIO_INTTYPE0_REG_OFFSET (0x10)
#define GPIO_INTTYPE1_REG_OFFSET (0x14)
#define GPIO_INTSTATUS_REG_OFFSET (0x18)

#define GPIO_PADDIR(dev)	E203_REG_ADDR(GPIO_REG_BASE(dev), GPIO_PADDIR_REG_OFFSET)
#define GPIO_PADIN(dev)		E203_REG_ADDR(GPIO_REG_BASE(dev), GPIO_PADIN_REG_OFFSET)
#define GPIO_PADOUT(dev)	E203_REG_ADDR(GPIO_REG_BASE(dev), GPIO_PADOUT_REG_OFFSET)
#define GPIO_INTEN(dev)		E203_REG_ADDR(GPIO_REG_BASE(dev), GPIO_INTEN_REG_OFFSET)
#define GPIO_INTTYPE0(dev)	E203_REG_ADDR(GPIO_REG_BASE(dev), GPIO_INTTYPE0_REG_OFFSET)
#define GPIO_INTTYPE1(dev)	E203_REG_ADDR(GPIO_REG_BASE(dev), GPIO_INTTYPE1_REG_OFFSET)
#define GPIO_INTSTATUS(dev)	E203_REG_ADDR(GPIO_REG_BASE(dev), GPIO_INTSTATUS_REG_OFFSET)

#define DEV_CFG(_dev) \
	((const struct nuclei_e203_gpio_config *)(_dev)->config)

#define NUCLEI_E203_GPIO_PIN_NUM  32U

struct nuclei_e203_gpio_config {
	struct gpio_driver_config common;
	DEVICE_MMIO_NAMED_ROM(reg_base);
};

struct nuclei_e203_gpio_data {
	struct gpio_driver_data common;
	DEVICE_MMIO_NAMED_RAM(reg_base);
	sys_slist_t cb;
};

/**
 * @brief Configure a single GPIO pin.
 *
 * Only direction (input/output) is supported by this controller. The
 * controller cannot drive a pin as both input and output simultaneously,
 * so requesting both is rejected with -ENOTSUP.
 *
 * @param dev   GPIO device instance.
 * @param pin   Pin number to configure.
 * @param flags Configuration flags (GPIO_INPUT / GPIO_OUTPUT).
 *
 * @retval 0        Pin configured successfully.
 * @retval -EINVAL  Pin number is out of range or not present on this port.
 * @retval -ENOTSUP Both GPIO_INPUT and GPIO_OUTPUT were requested.
 */
static int nuclei_e203_gpio_driver_configure(const struct device *dev,
					     gpio_pin_t pin,
					     gpio_flags_t flags)
{
	uint32_t paddir;

	/* Reject out-of-range pins before BIT(pin) can shift out of bounds;
	 * port_pin_mask also rejects pins not present on this controller.
	 */
	if (pin >= NUCLEI_E203_GPIO_PIN_NUM ||
	    !(DEV_CFG(dev)->common.port_pin_mask & BIT(pin))) {
		return -EINVAL;
	}

	/* Single direction bit per pin: input and output cannot be requested
	 * together, so reject instead of silently dropping one.
	 */
	if ((flags & (GPIO_OUTPUT | GPIO_INPUT)) == (GPIO_OUTPUT | GPIO_INPUT)) {
		return -ENOTSUP;
	}

	paddir = sys_read32(GPIO_PADDIR(dev));

	if (flags & GPIO_OUTPUT) {
		paddir |= BIT(pin);
	} else if (flags & GPIO_INPUT) {
		paddir &= ~BIT(pin);
	}

	sys_write32(paddir, GPIO_PADDIR(dev));

	return 0;
}

/**
 * @brief Read the raw state of all input pins of the port.
 *
 * @param dev   GPIO device instance.
 * @param value Pointer to store the raw port value.
 *
 * @retval 0 Always successful.
 */
static int nuclei_e203_port_get_raw(const struct device *dev,
				    gpio_port_value_t *value)
{
	uint32_t padin = sys_read32(GPIO_PADIN(dev));

	*value = padin;

	return 0;
}

/**
 * @brief Set the output state of the masked pins to @p value.
 *
 * The controller has no set/clear alias registers, so the read-modify-write
 * sequence is protected with irq_lock() against concurrent access.
 *
 * @param dev   GPIO device instance.
 * @param mask  Mask of pins to update.
 * @param value New output value for the masked pins.
 *
 * @retval 0 Always successful.
 */
static int nuclei_e203_port_set_masked_raw(const struct device *dev,
					   gpio_port_pins_t mask,
					   gpio_port_value_t value)
{
	unsigned int key;
	uint32_t padout;

	key = irq_lock();

	padout = sys_read32(GPIO_PADOUT(dev));

	padout = (padout & ~mask) | (value & mask);

	sys_write32(padout, GPIO_PADOUT(dev));

	irq_unlock(key);

	return 0;
}

/**
 * @brief Set the output state of the given pins to 1.
 *
 * @param dev  GPIO device instance.
 * @param pins Mask of pins to set.
 *
 * @retval 0 Always successful.
 */
static int nuclei_e203_port_set_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	unsigned int key;
	uint32_t padout;

	key = irq_lock();

	padout = sys_read32(GPIO_PADOUT(dev));

	padout |= pins;

	sys_write32(padout, GPIO_PADOUT(dev));

	irq_unlock(key);

	return 0;
}

/**
 * @brief Set the output state of the given pins to 0.
 *
 * @param dev  GPIO device instance.
 * @param pins Mask of pins to clear.
 *
 * @retval 0 Always successful.
 */
static int nuclei_e203_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	unsigned int key;
	uint32_t padout;

	key = irq_lock();

	padout = sys_read32(GPIO_PADOUT(dev));

	padout &= ~pins;

	sys_write32(padout, GPIO_PADOUT(dev));

	irq_unlock(key);

	return 0;
}

/**
 * @brief Toggle the output state of the given pins.
 *
 * @param dev  GPIO device instance.
 * @param mask Mask of pins to toggle.
 *
 * @retval 0 Always successful.
 */
static int nuclei_e203_port_toggle_bits(const struct device *dev,
					gpio_port_pins_t mask)
{
	unsigned int key;
	uint32_t padout;

	key = irq_lock();

	padout = sys_read32(GPIO_PADOUT(dev));

	padout ^= mask;

	sys_write32(padout, GPIO_PADOUT(dev));

	irq_unlock(key);

	return 0;
}

/**
 * @brief Configure the interrupt mode and trigger of a single pin.
 *
 * INTTYPE0/INTTYPE1 encode the trigger mode per pin:
 *   00 = high level, 10 = low level, 01 = rising edge, 11 = falling edge.
 * For edge mode the two edge bits are combined by setting both INTTYPE0
 * and INTTYPE1 when GPIO_INT_TRIG_BOTH is requested.
 *
 * @param dev  GPIO device instance.
 * @param pin  Pin number to configure.
 * @param mode Interrupt mode (disabled / level / edge).
 * @param trig Trigger type (low / high / both).
 *
 * @retval 0        Interrupt configured successfully.
 * @retval -EINVAL  Pin number is out of range or not present on this port.
 * @retval -ENOTSUP Invalid mode or trigger combination for this controller.
 */
static int nuclei_e203_pin_interrupt_configure(const struct device *dev,
					       gpio_pin_t pin,
					       enum gpio_int_mode mode,
					       enum gpio_int_trig trig)
{
	uint32_t inten, inttype0, inttype1;

	/* Out-of-range check first, so BIT(pin) never shifts past 32 bits. */
	if (pin >= NUCLEI_E203_GPIO_PIN_NUM ||
	    !(DEV_CFG(dev)->common.port_pin_mask & BIT(pin))) {
		return -EINVAL;
	}

	switch (mode) {
	case GPIO_INT_MODE_DISABLED:
		/* Disable interrupt for the pin. */
		inten = sys_read32(GPIO_INTEN(dev));
		inten &= ~BIT(pin);
		sys_write32(inten, GPIO_INTEN(dev));
		break;
	case GPIO_INT_MODE_LEVEL:
		/* Enable interrupt for the pin. */
		inten = sys_read32(GPIO_INTEN(dev));
		inten |= BIT(pin);
		sys_write32(inten, GPIO_INTEN(dev));

		if (trig == GPIO_INT_TRIG_HIGH) {
			/* High level trigger. */
			inttype0 = sys_read32(GPIO_INTTYPE0(dev));
			inttype0 &= ~BIT(pin);
			sys_write32(inttype0, GPIO_INTTYPE0(dev));

			inttype1 = sys_read32(GPIO_INTTYPE1(dev));
			inttype1 &= ~BIT(pin);
			sys_write32(inttype1, GPIO_INTTYPE1(dev));
		} else if (trig == GPIO_INT_TRIG_LOW) {
			/* Low level trigger. */
			inttype0 = sys_read32(GPIO_INTTYPE0(dev));
			inttype0 |= BIT(pin);
			sys_write32(inttype0, GPIO_INTTYPE0(dev));

			inttype1 = sys_read32(GPIO_INTTYPE1(dev));
			inttype1 &= ~BIT(pin);
			sys_write32(inttype1, GPIO_INTTYPE1(dev));
		} else {
			return -ENOTSUP;
		}
		break;
	case GPIO_INT_MODE_EDGE:
		/* Enable interrupt for the pin. */
		inten = sys_read32(GPIO_INTEN(dev));
		inten |= BIT(pin);
		sys_write32(inten, GPIO_INTEN(dev));

		/* Rising-edge trigger. */
		if ((trig & GPIO_INT_HIGH_1) != 0) {
			inttype0 = sys_read32(GPIO_INTTYPE0(dev));
			inttype0 &= ~BIT(pin);
			sys_write32(inttype0, GPIO_INTTYPE0(dev));

			inttype1 = sys_read32(GPIO_INTTYPE1(dev));
			inttype1 |= BIT(pin);
			sys_write32(inttype1, GPIO_INTTYPE1(dev));
		}

		/* Falling-edge trigger. */
		if ((trig & GPIO_INT_LOW_0) != 0) {
			inttype0 = sys_read32(GPIO_INTTYPE0(dev));
			inttype0 |= BIT(pin);
			sys_write32(inttype0, GPIO_INTTYPE0(dev));

			inttype1 = sys_read32(GPIO_INTTYPE1(dev));
			inttype1 |= BIT(pin);
			sys_write32(inttype1, GPIO_INTTYPE1(dev));
		}
		break;
	default:
		__ASSERT(false, "Invalid MODE %d passed to driver", mode);
		return -ENOTSUP;
	}

	return 0;
}

/**
 * @brief Add or remove a GPIO callback from the driver's callback list.
 *
 * @param dev      GPIO device instance.
 * @param callback Callback to add or remove.
 * @param set      True to add, false to remove.
 *
 * @retval 0       Callback added or removed successfully.
 * @retval -EINVAL Callback is already registered (when adding).
 */
static int nuclei_e203_manage_callback(const struct device *dev,
				       struct gpio_callback *callback,
				       bool set)
{
	struct nuclei_e203_gpio_data *data = (struct nuclei_e203_gpio_data *)dev->data;

	return gpio_manage_callback(&data->cb, callback, set);
}

static DEVICE_API(gpio, nuclei_e203_gpio_driver_api) = {
	.pin_configure = nuclei_e203_gpio_driver_configure,
	.port_get_raw = nuclei_e203_port_get_raw,
	.port_set_masked_raw = nuclei_e203_port_set_masked_raw,
	.port_set_bits_raw = nuclei_e203_port_set_bits_raw,
	.port_clear_bits_raw = nuclei_e203_port_clear_bits_raw,
	.port_toggle_bits = nuclei_e203_port_toggle_bits,
	.pin_interrupt_configure = nuclei_e203_pin_interrupt_configure,
	.manage_callback = nuclei_e203_manage_callback,
};

/**
 * @brief GPIO interrupt handler.
 *
 * INTSTATUS is read-to-clear: reading the register both reports the pins
 * that triggered the interrupt and clears the pending bits. The whole
 * status word is forwarded as the pin mask so that all pins pending at the
 * same time are dispatched to their callbacks.
 *
 * @param dev GPIO device instance.
 */
static void nuclei_e203_gpio_irq_handler(const struct device *dev)
{
	struct nuclei_e203_gpio_data *data = (struct nuclei_e203_gpio_data *)dev->data;
	uint32_t intstatus = sys_read32(GPIO_INTSTATUS(dev));

	/* Spurious interrupt: no pin is actually pending. */
	if (intstatus == 0) {
		return;
	}

	gpio_fire_callbacks(&data->cb, dev, intstatus);
}

#define GPIO_NUCLEI_E203_INIT(n)							\
											\
	static struct nuclei_e203_gpio_data nuclei_e203_gpio_##n##_data;		\
											\
	static const struct nuclei_e203_gpio_config nuclei_e203_gpio_##n##_config = {	\
		.common = {								\
			.port_pin_mask = GPIO_PORT_PIN_MASK_FROM_DT_INST(n),		\
		},									\
		DEVICE_MMIO_NAMED_ROM_INIT(reg_base, DT_DRV_INST(n))			\
	};										\
											\
	static int nuclei_e203_gpio_driver_init_##n(const struct device *dev)		\
	{										\
		sys_slist_init(&nuclei_e203_gpio_##n##_data.cb);			\
		DEVICE_MMIO_NAMED_MAP(dev, reg_base, K_MEM_CACHE_NONE);			\
		(void)sys_read32(GPIO_INTSTATUS(dev));					\
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority),			\
			    nuclei_e203_gpio_irq_handler, DEVICE_DT_INST_GET(n),	\
			    0);								\
		irq_enable(DT_INST_IRQN(n));						\
		return 0;								\
	}										\
											\
	DEVICE_DT_INST_DEFINE(n,							\
				nuclei_e203_gpio_driver_init_##n,			\
				NULL,							\
				&nuclei_e203_gpio_##n##_data,				\
				&nuclei_e203_gpio_##n##_config,				\
				POST_KERNEL,						\
				CONFIG_GPIO_INIT_PRIORITY,				\
				&nuclei_e203_gpio_driver_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_NUCLEI_E203_INIT)
