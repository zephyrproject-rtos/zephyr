/*
 * Copyright (c) 2022-2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Include esp-idf headers first to avoid redefining BIT() macro */
#include <hal/gpio_ll.h>
#include <hal/rtc_io_hal.h>
#include <soc/gpio_sig_map.h>

#include <power.h>
#include <esp_gpio_port.h>
#include <soc.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pinctrl/pinctrl_esp32_common.h>

#ifdef CONFIG_SOC_SERIES_ESP32C2
#define out	out.val
#define in	in.val
#define out_w1ts out_w1ts.val
#define out_w1tc out_w1tc.val
#elif CONFIG_SOC_SERIES_ESP32C3
/* gpio structs in esp32c3 series are different from xtensa ones */
#define out out.data
#define in in.data
#define out_w1ts out_w1ts.val
#define out_w1tc out_w1tc.val
#elif defined(CONFIG_SOC_SERIES_ESP32C5) || defined(CONFIG_SOC_SERIES_ESP32C61) ||                 \
	defined(CONFIG_SOC_SERIES_ESP32C6) || defined(CONFIG_SOC_SERIES_ESP32H2) ||                \
	defined(CONFIG_SOC_SERIES_ESP32P4) || defined(CONFIG_SOC_SERIES_ESP32S31)
/* gpio structs in esp32c6/h2 are also different */
#define out out.out_data_orig
#define in in.in_data_next
#define out_w1ts out_w1ts.val
#define out_w1tc out_w1tc.val
#endif

#define ESP32_INVALID_PORT_ADDR          0UL

#define ESP32_GPIO_PORT_ADDR(nodelabel)				\
	COND_CODE_1(DT_NODE_EXISTS(DT_NODELABEL(nodelabel)),	\
		(DT_REG_ADDR(DT_NODELABEL(nodelabel)),),	\
		(ESP32_INVALID_PORT_ADDR))

/**
 * @brief Array containing each GPIO port address.
 *
 * Entries will be an invalid address if the port is not enabled.
 */
static const uint32_t esp32_gpio_ports_addrs[] = {
	ESP32_GPIO_PORT_ADDR(gpio0)
	ESP32_GPIO_PORT_ADDR(gpio1)
};

/** Number of GPIO ports. */
static const size_t esp32_gpio_ports_cnt = ARRAY_SIZE(esp32_gpio_ports_addrs);

static inline bool rtc_gpio_is_valid_gpio(uint32_t gpio_num)
{
#if defined(SOC_RTCIO_INPUT_OUTPUT_SUPPORTED)
	return (gpio_num < SOC_GPIO_PIN_COUNT && rtc_io_num_map[gpio_num] >= 0);
#else
	return false;
#endif
}

static inline bool esp32_pin_is_valid(uint32_t pin)
{
	return ((BIT64(pin) & SOC_GPIO_VALID_GPIO_MASK) != 0);
}

static inline bool esp32_pin_is_output_capable(uint32_t pin)
{
	return ((BIT64(pin) & SOC_GPIO_VALID_OUTPUT_GPIO_MASK) != 0);
}

static int esp32_pin_apply_config(uint32_t pin, uint32_t flags, uint32_t drive_strength)
{
	gpio_dev_t *const gpio_base = (gpio_dev_t *)DT_REG_ADDR(DT_NODELABEL(gpio0));
	int ret = 0;

	if (!esp32_pin_is_valid(pin)) {
		return -EINVAL;
	}

#if defined(SOC_RTCIO_INPUT_OUTPUT_SUPPORTED)
	if (rtc_gpio_is_valid_gpio(pin)) {
		rtcio_hal_function_select(rtc_io_num_map[pin], RTCIO_LL_FUNC_DIGITAL);
	}
#endif

	if (pin >= GPIO_NUM_MAX) {
		ret = -EINVAL;
		goto end;
	}

	/* Set pin function as GPIO */
	gpio_ll_func_sel(&GPIO, pin, PIN_FUNC_GPIO);

	/*
	 * Since we always configure the pin in DIGITAL mode (RTCIO_LL_FUNC_DIGITAL),
	 * we must use the GPIO module's pull resistors, not the RTC IO pull resistors.
	 * The RTC IO pull resistors only work when the pin is in RTC mode.
	 */
	if (flags & ESP32_PULL_UP_FLAG) {
		gpio_ll_pulldown_dis(&GPIO, pin);
		gpio_ll_pullup_en(&GPIO, pin);
	} else if (flags & ESP32_PULL_DOWN_FLAG) {
		gpio_ll_pullup_dis(&GPIO, pin);
		gpio_ll_pulldown_en(&GPIO, pin);
	} else if (flags & ESP32_NO_PULL_FLAG) {
		gpio_ll_pullup_dis(&GPIO, pin);
		gpio_ll_pulldown_dis(&GPIO, pin);
	}

	if (flags & ESP32_DIR_OUT_FLAG) {
		if (!esp32_pin_is_output_capable(pin)) {
			ret = -EINVAL;
			goto end;
		}

		if (flags & ESP32_OPEN_DRAIN_FLAG) {
			gpio_ll_od_enable(gpio_base, pin);
		} else {
			gpio_ll_od_disable(gpio_base, pin);
		}

		if (drive_strength != 0U) {
			gpio_drive_cap_t cap = (gpio_drive_cap_t)(drive_strength - 1U);

			/* ESP32 RTC pads take drive strength from RTCIO registers. */
			if (IS_ENABLED(CONFIG_SOC_SERIES_ESP32) && rtc_gpio_is_valid_gpio(pin)) {
#if defined(SOC_RTCIO_INPUT_OUTPUT_SUPPORTED)
				rtcio_hal_set_drive_capability(rtc_io_num_map[pin], cap);
#endif
			} else {
				gpio_ll_set_drive_capability(gpio_base, pin, cap);
			}
		}

		/* Set output pin initial value */
		if (flags & ESP32_PIN_OUT_HIGH_FLAG) {
			gpio_ll_set_level(gpio_base, pin, 1);
		} else if (flags & ESP32_PIN_OUT_LOW_FLAG) {
			gpio_ll_set_level(gpio_base, pin, 0);
		}

		gpio_ll_output_enable(&GPIO, pin);
		esp_rom_gpio_matrix_out(pin, SIG_GPIO_OUT_IDX, false, false);
	} else {
		if (!(flags & ESP32_PIN_OUT_EN_FLAG)) {
			gpio_ll_output_disable(&GPIO, pin);
		}
	}

	if (flags & (ESP32_DIR_INP_FLAG | ESP32_PIN_IN_EN_FLAG)) {
		gpio_ll_input_enable(&GPIO, pin);
	} else {
		gpio_ll_input_disable(&GPIO, pin);
	}

end:
	return ret;
}

static int esp32_pin_configure(const uint32_t pin_mux, const uint32_t pin_cfg)
{
	uint32_t port_addr;
	uint32_t pin_num = ESP32_PIN_NUM(pin_mux);
	uint32_t sig_in = ESP32_PIN_SIGI(pin_mux);
	uint32_t sig_out = ESP32_PIN_SIGO(pin_mux);
	uint32_t flags = 0;

	if (esp_gpio_pad_port(pin_num) >= esp32_gpio_ports_cnt) {
		return -EINVAL;
	}

	port_addr = esp32_gpio_ports_addrs[esp_gpio_pad_port(pin_num)];

	if (port_addr == ESP32_INVALID_PORT_ADDR) {
		return -EINVAL;
	}

	switch (ESP32_PIN_BIAS(pin_cfg)) {
	case ESP32_NO_PULL:
		flags |= ESP32_NO_PULL_FLAG;
		break;
	case ESP32_PULL_UP:
		flags |= ESP32_PULL_UP_FLAG;
		break;
	case ESP32_PULL_DOWN:
		flags |= ESP32_PULL_DOWN_FLAG;
		break;
	default:
		break;
	}

	switch (ESP32_PIN_DRV(pin_cfg)) {
	case ESP32_PUSH_PULL:
		flags |= ESP32_PUSH_PULL_FLAG;
		break;
	case ESP32_OPEN_DRAIN:
		flags |= ESP32_OPEN_DRAIN_FLAG;
		break;
	default:
		break;
	}

	if (sig_in == ESP_SIG_INVAL && sig_out == ESP_SIG_INVAL) {
		return -ENOTSUP;
	}

	if (sig_in != ESP_SIG_INVAL) {
		flags |= ESP32_DIR_INP_FLAG;
	}

	if (sig_out != ESP_SIG_INVAL) {
		flags |= ESP32_DIR_OUT_FLAG;
	}

	switch (ESP32_PIN_MODE_OUT(pin_cfg)) {
	case ESP32_PIN_OUT_HIGH:
		flags |= ESP32_PIN_OUT_HIGH_FLAG;
		break;
	case ESP32_PIN_OUT_LOW:
		flags |= ESP32_PIN_OUT_LOW_FLAG;
		break;
	default:
		break;
	}

	if (ESP32_PIN_EN_DIR(pin_cfg) & ESP32_PIN_OUT_EN) {
		flags |= ESP32_PIN_OUT_EN_FLAG;
	}

	if (ESP32_PIN_EN_DIR(pin_cfg) & ESP32_PIN_IN_EN) {
		flags |= ESP32_PIN_IN_EN_FLAG;
	}

	if (ESP32_PIN_SLEEP_HOLD(pin_cfg) == ESP32_PIN_SLEEP_HOLD_EN) {
		flags |= ESP32_SLEEP_HOLD_FLAG;
	}

	if (ESP32_PIN_OUT_INV(pin_cfg) == ESP32_PIN_OUT_INV_EN) {
		flags |= ESP32_OUT_INV_FLAG;
	}

	if (flags & ESP32_PIN_OUT_HIGH_FLAG) {
		gpio_dev_t *const gpio_dev = (gpio_dev_t *)DT_REG_ADDR(DT_NODELABEL(gpio0));

		if (esp_gpio_pad_port(pin_num) == 0) {
			gpio_dev->out_w1ts = BIT(pin_num);
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(gpio1))
		} else {
			gpio_dev->out1_w1ts.val = BIT(esp_gpio_pad_pin(pin_num));
#endif
		}
	}

	if (flags & ESP32_PIN_OUT_LOW_FLAG) {
		gpio_dev_t *const gpio_dev = (gpio_dev_t *)DT_REG_ADDR(DT_NODELABEL(gpio0));

		if (esp_gpio_pad_port(pin_num) == 0) {
			gpio_dev->out_w1tc = BIT(pin_num);
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(gpio1))
		} else {
			gpio_dev->out1_w1tc.val = BIT(esp_gpio_pad_pin(pin_num));
#endif
		}
	}

	esp32_pin_apply_config(pin_num, flags, ESP32_PIN_DRIVE_STRENGTH(pin_cfg));

	if (flags & ESP32_DIR_OUT_FLAG) {
		esp_rom_gpio_matrix_out(pin_num, sig_out, (flags & ESP32_OUT_INV_FLAG) != 0U, 0);
	}

	if (flags & ESP32_DIR_INP_FLAG) {
		esp_rom_gpio_matrix_in(pin_num, sig_in, 0);
	}

#if CONFIG_PM
	bool hold_en = (flags & ESP32_SLEEP_HOLD_FLAG);

	int key = irq_lock();

	/* Enable pin pad state hold while in low power mode */
	esp32_sleep_gpio_hold_config(pin_num, hold_en);

	irq_unlock(key);
#endif

	return 0;
}

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt,
			   uintptr_t reg)
{
	uint32_t pin_mux, pin_cfg;
	int ret = 0;

	ARG_UNUSED(reg);

	for (uint8_t i = 0U; i < pin_cnt; i++) {
		pin_mux = pins[i].pinmux;
		pin_cfg = pins[i].pincfg;

		ret = esp32_pin_configure(pin_mux, pin_cfg);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}
