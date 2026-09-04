/*
 * Copyright (c) 2026 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuvoton_npcm_gpio

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_NPCM_MIWU
#include "soc_dt.h"
#include "soc_miwu.h"
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(gpio_npcm, CONFIG_GPIO_LOG_LEVEL);

/*
 * Byte offsets of the port registers. Bit n represents pin n in every
 * register. Series with a different layout provide another initializer
 * selected by compatible in NPCM_GPIO_REGS().
 */
struct npcm_gpio_regs {
	uint8_t pdout;
	uint8_t pdin;
	uint8_t pdir;
	uint8_t ppull;  /* pull resistor enable */
	uint8_t ppud;   /* 0 pull-up, 1 pull-down */
	uint8_t potype; /* 0 push-pull, 1 open-drain */
};

#define NPCM_GPIO_REGS(n)                                                                          \
	{                                                                                          \
		.pdout = 0x00,                                                                     \
		.pdin = 0x01,                                                                      \
		.pdir = 0x02,                                                                      \
		.ppull = 0x03,                                                                     \
		.ppud = 0x04,                                                                      \
		.potype = 0x06,                                                                    \
	}

/* DEVALTCX bit enabling pull resistors on open-drain outputs. */
#define NPCM_SCFG_DEVALTCX            0x24
#define NPCM_DEVALTCX_GPIO_OUT_PULLEN BIT(7)

#define NPCM_GPIO_HAS_PINCTRL DT_ANY_INST_HAS_PROP_STATUS_OKAY(pinctrl_0)

#define NPCM_GPIO_PORT_PIN_NUM 8

struct gpio_npcm_config {
	struct gpio_driver_config common;
	mm_reg_t base; /* port registers */
	mm_reg_t scfg_base;
	struct npcm_gpio_regs regs;
#ifdef CONFIG_NPCM_MIWU
	/* Wake-up input of each pin, NPCM_MIWU_TABLE_NONE if the pin has none */
	struct npcm_wui wui_maps[NPCM_GPIO_PORT_PIN_NUM];
#endif
#if NPCM_GPIO_HAS_PINCTRL
	const struct pinctrl_dev_config *pcfg;
#endif
};

struct gpio_npcm_data {
	struct gpio_driver_data common;
	struct k_spinlock lock;
#ifdef CONFIG_NPCM_MIWU
	sys_slist_t callbacks;
	/* One MIWU callback per pin; the MIWU driver calls back with the port device */
	struct miwu_callback miwu_cb[NPCM_GPIO_PORT_PIN_NUM];
#endif
};

static void npcm_reg_update(mm_reg_t addr, uint8_t mask, bool set)
{
	uint8_t val = sys_read8(addr);

	sys_write8(set ? (val | mask) : (val & ~mask), addr);
}

static int gpio_npcm_pin_configure(const struct device *dev, gpio_pin_t pin, gpio_flags_t flags)
{
	const struct gpio_npcm_config *cfg = dev->config;
	const struct npcm_gpio_regs *r = &cfg->regs;
	struct gpio_npcm_data *data = dev->data;
	const uint8_t mask = BIT(pin);
	k_spinlock_key_t key;

	/* NPCM does not support open-source outputs. */
	if ((flags & GPIO_SINGLE_ENDED) != 0 && (flags & GPIO_LINE_OPEN_DRAIN) == 0) {
		return -ENOTSUP;
	}
	if ((flags & GPIO_PULL_UP) != 0 && (flags & GPIO_PULL_DOWN) != 0) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	/* Select input before changing the output state to prevent a stale level. */
	if ((flags & GPIO_OUTPUT) == 0) {
		npcm_reg_update(cfg->base + r->pdir, mask, false);
	}

	npcm_reg_update(cfg->base + r->potype, mask, (flags & GPIO_OPEN_DRAIN) == GPIO_OPEN_DRAIN);

	/* Output pull resistors are effective only in open-drain mode. */
	if ((flags & (GPIO_PULL_UP | GPIO_PULL_DOWN)) != 0) {
		npcm_reg_update(cfg->base + r->ppud, mask, (flags & GPIO_PULL_DOWN) != 0);
		npcm_reg_update(cfg->base + r->ppull, mask, true);
	} else {
		npcm_reg_update(cfg->base + r->ppull, mask, false);
	}

	if ((flags & GPIO_OUTPUT) != 0) {
		if ((flags & GPIO_OUTPUT_INIT_HIGH) != 0) {
			npcm_reg_update(cfg->base + r->pdout, mask, true);
		} else if ((flags & GPIO_OUTPUT_INIT_LOW) != 0) {
			npcm_reg_update(cfg->base + r->pdout, mask, false);
		} else {
			/* No initial level requested; keep the current PDOUT value. */
		}
		npcm_reg_update(cfg->base + r->pdir, mask, true);
	}

	k_spin_unlock(&data->lock, key);

	return 0;
}

#ifdef CONFIG_GPIO_GET_CONFIG
static int gpio_npcm_pin_get_config(const struct device *dev, gpio_pin_t pin,
				    gpio_flags_t *out_flags)
{
	const struct gpio_npcm_config *cfg = dev->config;
	const struct npcm_gpio_regs *r = &cfg->regs;
	const uint8_t mask = BIT(pin);
	gpio_flags_t flags;

	if ((sys_read8(cfg->base + r->pdir) & mask) != 0) {
		flags = GPIO_OUTPUT;
		flags |= (sys_read8(cfg->base + r->pdout) & mask) != 0 ? GPIO_OUTPUT_INIT_HIGH
								       : GPIO_OUTPUT_INIT_LOW;
		if ((sys_read8(cfg->base + r->potype) & mask) != 0) {
			flags |= GPIO_OPEN_DRAIN;
		}
	} else {
		flags = GPIO_INPUT;
	}

	if ((sys_read8(cfg->base + r->ppull) & mask) != 0) {
		flags |= (sys_read8(cfg->base + r->ppud) & mask) != 0 ? GPIO_PULL_DOWN
								      : GPIO_PULL_UP;
	}

	*out_flags = flags;

	return 0;
}
#endif /* CONFIG_GPIO_GET_CONFIG */

static int gpio_npcm_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	const struct gpio_npcm_config *cfg = dev->config;

	*value = sys_read8(cfg->base + cfg->regs.pdin);

	return 0;
}

static int gpio_npcm_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
					 gpio_port_value_t value)
{
	const struct gpio_npcm_config *cfg = dev->config;
	const mm_reg_t pdout = cfg->base + cfg->regs.pdout;
	struct gpio_npcm_data *data = dev->data;
	k_spinlock_key_t key;
	uint8_t out;

	key = k_spin_lock(&data->lock);

	out = sys_read8(pdout);
	sys_write8((out & ~mask) | (value & mask), pdout);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int gpio_npcm_port_set_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	return gpio_npcm_port_set_masked_raw(dev, pins, pins);
}

static int gpio_npcm_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	return gpio_npcm_port_set_masked_raw(dev, pins, 0);
}

static int gpio_npcm_port_toggle_bits(const struct device *dev, gpio_port_pins_t pins)
{
	const struct gpio_npcm_config *cfg = dev->config;
	const mm_reg_t pdout = cfg->base + cfg->regs.pdout;
	struct gpio_npcm_data *data = dev->data;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);

	sys_write8(sys_read8(pdout) ^ pins, pdout);

	k_spin_unlock(&data->lock, key);

	return 0;
}

#ifdef CONFIG_NPCM_MIWU
/*
 * A port has no interrupt of its own. Each pin is one wake-up input (WUI) of
 * the Multi-Input Wake-Up Unit (MIWU), so pin interrupts are configured and
 * delivered through the MIWU driver.
 */
static int gpio_npcm_pin_interrupt_configure(const struct device *dev, gpio_pin_t pin,
					     enum gpio_int_mode mode, enum gpio_int_trig trig)
{
	const struct gpio_npcm_config *cfg = dev->config;
	const struct npcm_wui *wui = &cfg->wui_maps[pin];
	enum miwu_int_mode miwu_mode;
	enum miwu_int_trig miwu_trig;
	int ret;

	if (wui->table == NPCM_MIWU_TABLE_NONE) {
		LOG_ERR("%s pin %d has no wake-up input", dev->name, pin);
		return -EINVAL;
	}

#ifdef CONFIG_GPIO_ENABLE_DISABLE_INTERRUPT
	if (mode == GPIO_INT_MODE_DISABLE_ONLY) {
		npcm_miwu_irq_disable(wui);
		return 0;
	} else if (mode == GPIO_INT_MODE_ENABLE_ONLY) {
		npcm_miwu_irq_enable(wui);
		return 0;
	}
#endif /* CONFIG_GPIO_ENABLE_DISABLE_INTERRUPT */

	/* Keep the interrupt disabled while updating its trigger configuration. */
	npcm_miwu_irq_disable(wui);

	if (mode == GPIO_INT_MODE_DISABLED) {
		return 0;
	}

	miwu_mode = (mode == GPIO_INT_MODE_EDGE) ? NPCM_MIWU_MODE_EDGE : NPCM_MIWU_MODE_LEVEL;

	switch (trig) {
	case GPIO_INT_TRIG_LOW:
		miwu_trig = NPCM_MIWU_TRIG_LOW;
		break;
	case GPIO_INT_TRIG_HIGH:
		miwu_trig = NPCM_MIWU_TRIG_HIGH;
		break;
	case GPIO_INT_TRIG_BOTH:
		miwu_trig = NPCM_MIWU_TRIG_BOTH;
		break;
	default:
		return -EINVAL;
	}

	ret = npcm_miwu_interrupt_configure(wui, miwu_mode, miwu_trig);
	if (ret != 0) {
		return ret;
	}

	npcm_miwu_irq_enable(wui);

	return 0;
}

static int gpio_npcm_manage_callback(const struct device *dev, struct gpio_callback *callback,
				     bool set)
{
	struct gpio_npcm_data *data = dev->data;
	k_spinlock_key_t key;
	int ret;

	key = k_spin_lock(&data->lock);

	ret = gpio_manage_callback(&data->callbacks, callback, set);

	k_spin_unlock(&data->lock, key);

	return ret;
}

/* Called by the MIWU driver when the wake-up input of a pin issued an event. */
static void gpio_npcm_miwu_isr(const struct device *dev, struct npcm_wui *wui)
{
	const struct gpio_npcm_config *cfg = dev->config;
	struct gpio_npcm_data *data = dev->data;

	for (uint8_t pin = 0; pin < NPCM_GPIO_PORT_PIN_NUM; pin++) {
		const struct npcm_wui *pin_wui = &cfg->wui_maps[pin];

		if (pin_wui->table == wui->table && pin_wui->group == wui->group &&
		    pin_wui->bit == wui->bit) {
			gpio_fire_callbacks(&data->callbacks, dev, BIT(pin));
			break;
		}
	}
}

/* Register one MIWU callback for every pin that is connected to a wake-up input. */
static int gpio_npcm_miwu_register(const struct device *dev)
{
	const struct gpio_npcm_config *cfg = dev->config;
	struct gpio_npcm_data *data = dev->data;

	for (uint8_t pin = 0; pin < NPCM_GPIO_PORT_PIN_NUM; pin++) {
		const struct npcm_wui *wui = &cfg->wui_maps[pin];
		int ret;

		if (wui->table == NPCM_MIWU_TABLE_NONE) {
			continue;
		}

		npcm_miwu_init_dev_callback(&data->miwu_cb[pin], wui, gpio_npcm_miwu_isr, dev);
		ret = npcm_miwu_manage_callback(&data->miwu_cb[pin], true);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}
#endif /* CONFIG_NPCM_MIWU */

static int gpio_npcm_init(const struct device *dev)
{
	const struct gpio_npcm_config *cfg = dev->config;

#if NPCM_GPIO_HAS_PINCTRL
	if (cfg->pcfg != NULL) {
		int ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);

		if (ret < 0) {
			return ret;
		}
	}
#endif

	/*
	 * Enable output pulls globally. The PxPULL register still controls each
	 * pin independently.
	 */
	npcm_reg_update(cfg->scfg_base + NPCM_SCFG_DEVALTCX, NPCM_DEVALTCX_GPIO_OUT_PULLEN, true);

#ifdef CONFIG_NPCM_MIWU
	return gpio_npcm_miwu_register(dev);
#else
	return 0;
#endif
}

static DEVICE_API(gpio, gpio_npcm_api) = {
	.pin_configure = gpio_npcm_pin_configure,
#ifdef CONFIG_GPIO_GET_CONFIG
	.pin_get_config = gpio_npcm_pin_get_config,
#endif
	.port_get_raw = gpio_npcm_port_get_raw,
	.port_set_masked_raw = gpio_npcm_port_set_masked_raw,
	.port_set_bits_raw = gpio_npcm_port_set_bits_raw,
	.port_clear_bits_raw = gpio_npcm_port_clear_bits_raw,
	.port_toggle_bits = gpio_npcm_port_toggle_bits,
#ifdef CONFIG_NPCM_MIWU
	.pin_interrupt_configure = gpio_npcm_pin_interrupt_configure,
	.manage_callback = gpio_npcm_manage_callback,
#endif
};

#define GPIO_NPCM_PINCTRL_DEFINE(n)                                                                \
	IF_ENABLED(DT_INST_PINCTRL_HAS_NAME(n, default), (PINCTRL_DT_INST_DEFINE(n);))
#define GPIO_NPCM_PINCTRL_INIT(n)                                                                  \
	IF_ENABLED(DT_INST_PINCTRL_HAS_NAME(n, default),                                           \
		   (.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),))

/* A port without wui-maps has no wake-up inputs, so its pins cannot issue interrupts. */
#ifdef CONFIG_NPCM_MIWU
#define GPIO_NPCM_WUI_NONE(i, _) {.table = NPCM_MIWU_TABLE_NONE}
#define GPIO_NPCM_WUI_MAPS_CHECK(n)                                                                \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, wui_maps),                                             \
		   (BUILD_ASSERT(NPCM_DT_WUI_ITEMS_LEN(n) == NPCM_GPIO_PORT_PIN_NUM,               \
				 "wui-maps must have one entry per pin");))
#define GPIO_NPCM_WUI_MAPS_INIT(n)                                                                 \
	.wui_maps = COND_CODE_1(DT_INST_NODE_HAS_PROP(n, wui_maps),                                \
				(NPCM_DT_WUI_ITEMS_LIST(n)),                                       \
				({LISTIFY(NPCM_GPIO_PORT_PIN_NUM, GPIO_NPCM_WUI_NONE, (,))})),
#else
#define GPIO_NPCM_WUI_MAPS_CHECK(n)
#define GPIO_NPCM_WUI_MAPS_INIT(n)
#endif

#define GPIO_NPCM_INIT(n)                                                                          \
	GPIO_NPCM_PINCTRL_DEFINE(n)                                                                \
	GPIO_NPCM_WUI_MAPS_CHECK(n)                                                                \
                                                                                                   \
	static const struct gpio_npcm_config gpio_npcm_cfg_##n = {                                 \
		.common = {.port_pin_mask = GPIO_PORT_PIN_MASK_FROM_DT_INST(n)},                   \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.scfg_base = DT_REG_ADDR(DT_INST_PHANDLE(n, nuvoton_scfg)),                        \
		.regs = NPCM_GPIO_REGS(n),                                                         \
		GPIO_NPCM_WUI_MAPS_INIT(n) GPIO_NPCM_PINCTRL_INIT(n)};                             \
                                                                                                   \
	static struct gpio_npcm_data gpio_npcm_data_##n;                                           \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, gpio_npcm_init, NULL, &gpio_npcm_data_##n, &gpio_npcm_cfg_##n,    \
			      PRE_KERNEL_1, CONFIG_GPIO_INIT_PRIORITY, &gpio_npcm_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_NPCM_INIT)
