/*
 * Copyright (c) 2025 TOKITA Hiroshi
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pinctrl/pinctrl_bcm2712_common.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>

#define BCM2712_MUX_MASK       0xfU
#define BCM2712_PULL_MASK      0x3U
#define BCM2712_PULL_UP        2U
#define BCM2712_MAX_SELECTOR   8U
#define BCM2712_EMMC_PAD_COUNT 11U

#define BCM2712_CHECK_BIAS(node_id)                                                                \
	BUILD_ASSERT((DT_PROP(node_id, bias_pull_up) + DT_PROP(node_id, bias_pull_down) +          \
		      DT_PROP(node_id, bias_disable)) <= 1,                                        \
		     DT_NODE_PATH(node_id) ": specify at most one bias property");

/* Map the controllers before devices that apply pinctrl in PRE_KERNEL_1. */
#define BCM2712_PINCTRL_DEFINE(node_id, pinctrl_layout)                                            \
	DT_FOREACH_CHILD_VARGS(node_id, DT_FOREACH_CHILD, BCM2712_CHECK_BIAS)                      \
	static struct bcm2712_pinctrl_data pinctrl_data_##node_id;                                 \
	static const struct bcm2712_pinctrl_config pinctrl_config_##node_id = {                    \
		DEVICE_MMIO_ROM_INIT(node_id),                                                     \
		.layout = &(pinctrl_layout),                                                       \
	};                                                                                         \
	DEVICE_DT_DEFINE(node_id, bcm2712_pinctrl_init, NULL, &pinctrl_data_##node_id,             \
			 &pinctrl_config_##node_id, PRE_KERNEL_1, 0, NULL);

#define BCM2712_MATCH_brcm_bcm2712_pinctrl       1
#define BCM2712_MATCH_brcm_bcm2712_aon_pinctrl   1
#define BCM2712_MATCH_brcm_bcm2712c0_pinctrl     1
#define BCM2712_MATCH_brcm_bcm2712c0_aon_pinctrl 1
#define BCM2712_MATCH_brcm_bcm2712d0_pinctrl     1
#define BCM2712_MATCH_brcm_bcm2712d0_aon_pinctrl 1

#define BCM2712_LAYOUT_brcm_bcm2712_pinctrl       c0_main_layout
#define BCM2712_LAYOUT_brcm_bcm2712_aon_pinctrl   c0_aon_layout
#define BCM2712_LAYOUT_brcm_bcm2712c0_pinctrl     c0_main_layout
#define BCM2712_LAYOUT_brcm_bcm2712c0_aon_pinctrl c0_aon_layout
#define BCM2712_LAYOUT_brcm_bcm2712d0_pinctrl     d0_main_layout
#define BCM2712_LAYOUT_brcm_bcm2712d0_aon_pinctrl d0_aon_layout

/* Use the selected binding so a node with a fallback compatible is defined once. */
#define BCM2712_PINCTRL_NODE_DEFINE(node_id)                                                       \
	IF_ENABLED(UTIL_CAT(BCM2712_MATCH_, DT_BINDING_COMPAT_TOKEN(node_id)),               \
		   (BCM2712_PINCTRL_DEFINE(                                                       \
			   node_id, UTIL_CAT(BCM2712_LAYOUT_, DT_BINDING_COMPAT_TOKEN(node_id)))))

struct bcm2712_pinctrl_layout {
	const uint8_t *pin_numbers;
	const uint8_t *max_selectors;
	uint8_t gpio_count;
	uint8_t mux_offset;
	uint8_t pull_offset;
	uint8_t first_pull_slot;
	bool always_on;
	bool d0;
};

struct bcm2712_pinctrl_config {
	DEVICE_MMIO_ROM;
	const struct bcm2712_pinctrl_layout *layout;
};

struct bcm2712_pinctrl_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

/* Mux selectors run from zero through each pin's maximum, listed in register order. */
static const uint8_t c0_main_max_selectors[] = {
	7, 8, 7, 6, 7, 8, 8, 8, 8, 7, 8, 8, 8, 8, 8, 7, 7, 8, 7, 8, 8, 8, 8, 8, 7, 8, 7,
	7, 6, 6, 7, 7, 7, 6, 7, 6, 6, 7, 7, 6, 5, 5, 8, 8, 8, 8, 7, 5, 4, 4, 3, 4, 3, 3,
};

/* D0 omits some GPIO numbers and packs the remaining pins together. */
static const uint8_t d0_main_pins[] = {
	1,  2,  3,  4,  10, 11, 12, 13, 14, 15, 18, 19, 20, 21,
	22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35,
};

static const uint8_t d0_main_max_selectors[] = {
	8, 8, 7, 7, 6, 5, 4, 4, 6, 6, 2, 3, 5, 5, 3, 2, 7, 7, 7, 6, 5, 3, 3, 3, 3, 3, 3, 3,
};

static const uint8_t c0_aon_max_selectors[] = {
	6, 8, 8, 7, 8, 7, 6, 6, 6, 6, 8, 8, 8, 8, 8, 7, 7,
};

static const uint8_t d0_aon_pins[] = {0, 1, 2, 3, 4, 5, 6, 8, 9, 12, 13, 14};
static const uint8_t d0_aon_max_selectors[] = {
	6, 8, 8, 6, 6, 5, 5, 5, 7, 7, 7, 8,
};

static const uint8_t sgpio_max_selectors[] = {4, 4, 5, 4, 4, 3};

BUILD_ASSERT(ARRAY_SIZE(d0_main_pins) == ARRAY_SIZE(d0_main_max_selectors));
BUILD_ASSERT(ARRAY_SIZE(d0_aon_pins) == ARRAY_SIZE(d0_aon_max_selectors));

static const struct bcm2712_pinctrl_layout c0_main_layout __maybe_unused = {
	.max_selectors = c0_main_max_selectors,
	.gpio_count = ARRAY_SIZE(c0_main_max_selectors),
	.pull_offset = 0x1c,
	.first_pull_slot = 7,
};

static const struct bcm2712_pinctrl_layout d0_main_layout __maybe_unused = {
	.pin_numbers = d0_main_pins,
	.max_selectors = d0_main_max_selectors,
	.gpio_count = ARRAY_SIZE(d0_main_max_selectors),
	.pull_offset = 0x10,
	.first_pull_slot = 5,
	.d0 = true,
};

static const struct bcm2712_pinctrl_layout c0_aon_layout __maybe_unused = {
	.max_selectors = c0_aon_max_selectors,
	.gpio_count = ARRAY_SIZE(c0_aon_max_selectors),
	.mux_offset = 0x0c,
	.pull_offset = 0x18,
	.first_pull_slot = 10,
	.always_on = true,
};

static const struct bcm2712_pinctrl_layout d0_aon_layout __maybe_unused = {
	.pin_numbers = d0_aon_pins,
	.max_selectors = d0_aon_max_selectors,
	.gpio_count = ARRAY_SIZE(d0_aon_max_selectors),
	.mux_offset = 0x0c,
	.pull_offset = 0x14,
	.first_pull_slot = 9,
	.always_on = true,
	.d0 = true,
};

static int bcm2712_gpio_slot(const struct bcm2712_pinctrl_layout *layout, uint32_t pin_num)
{
	if (layout->pin_numbers == NULL) {
		return pin_num < layout->gpio_count ? (int)pin_num : -EINVAL;
	}

	for (uint8_t i = 0; i < layout->gpio_count; i++) {
		if (layout->pin_numbers[i] == pin_num) {
			return i;
		}
	}

	return -EINVAL;
}

static void bcm2712_update_field(mm_reg_t reg, uint32_t shift, uint32_t mask, uint32_t value)
{
	uint32_t previous = sys_read32(reg);

	sys_write32((previous & ~(mask << shift)) | (value << shift), reg);
}

int brcm_bcm2712_pinctrl_configure_pin(const struct brcm_bcm2712_pinctrl_pinconfig *pin)
{
	if (pin == NULL) {
		return -EINVAL;
	}

	const struct device *dev = pin->dev;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	const struct bcm2712_pinctrl_config *config = dev->config;
	struct bcm2712_pinctrl_data *data = dev->data;
	const struct bcm2712_pinctrl_layout *layout = config->layout;
	uint32_t pin_type = pin->pinmux >> 16;
	uint32_t pin_num = (pin->pinmux >> 4) & 0xffU;
	uint32_t selector = pin->pinmux & BCM2712_MUX_MASK;
	uint32_t d0_override = (pin->pinmux >> 12) & BCM2712_MUX_MASK;
	bool pad_only = pin_type == BCM2712_PIN_TYPE_EMMC;
	uint32_t mux_offset = 0U;
	uint32_t mux_shift = 0U;
	uint32_t pull_slot = 0U;
	uint8_t max_selector = 0U;
	mm_reg_t base;
	k_spinlock_key_t key;
	int gpio_slot;

	if (pin_type > BCM2712_PIN_TYPE_EMMC || selector > BCM2712_MAX_SELECTOR ||
	    d0_override > BCM2712_MAX_SELECTOR + 1U ||
	    (pin->set_pull && pin->pull > BCM2712_PULL_UP) ||
	    (pin_type != BCM2712_PIN_TYPE_GPIO && d0_override != 0U)) {
		return -EINVAL;
	}

	if (pad_only) {
		if (layout->always_on || pin_num >= BCM2712_EMMC_PAD_COUNT || selector != 0U) {
			return -EINVAL;
		}
		pull_slot = layout->first_pull_slot + layout->gpio_count + pin_num;
	} else if (pin_type == BCM2712_PIN_TYPE_SGPIO) {
		if (!layout->always_on || pin_num >= ARRAY_SIZE(sgpio_max_selectors)) {
			return -EINVAL;
		}
		if (pin->set_pull) {
			return -ENOTSUP;
		}
		/* SGPIO0-3 share the first word. SGPIO4 and 5 each have their own. */
		mux_offset = pin_num < 4U ? 0U : (pin_num - 3U) * sizeof(uint32_t);
		mux_shift = pin_num < 4U ? pin_num * 4U : 0U;
		max_selector = sgpio_max_selectors[pin_num];
	} else {
		gpio_slot = bcm2712_gpio_slot(layout, pin_num);
		if (gpio_slot < 0) {
			return gpio_slot;
		}
		mux_offset = layout->mux_offset + ((uint32_t)gpio_slot / 8U) * sizeof(uint32_t);
		mux_shift = ((uint32_t)gpio_slot % 8U) * 4U;
		pull_slot = layout->first_pull_slot + (uint32_t)gpio_slot;
		max_selector = layout->max_selectors[gpio_slot];
	}

	if (!pad_only) {
		if (layout->d0 && d0_override != 0U) {
			/* The override stores the hardware selector plus one. */
			selector = d0_override - 1U;
		}
		if (selector > max_selector) {
			return -EINVAL;
		}
	}

	base = DEVICE_MMIO_GET(dev);
	key = k_spin_lock(&data->lock);
	if (!pad_only) {
		bcm2712_update_field(base + mux_offset, mux_shift, BCM2712_MUX_MASK, selector);
	}
	if (pin->set_pull) {
		/* Each pull register holds fifteen two-bit fields. */
		bcm2712_update_field(base + layout->pull_offset +
					     (pull_slot / 15U) * sizeof(uint32_t),
				     (pull_slot % 15U) * 2U, BCM2712_PULL_MASK, pin->pull);
	}
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bcm2712_pinctrl_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

DT_FOREACH_STATUS_OKAY_NODE(BCM2712_PINCTRL_NODE_DEFINE)
