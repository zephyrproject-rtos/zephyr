/*
 * Copyright (c) 2025 TOKITA Hiroshi
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>
#include "pinctrl_soc.h"

LOG_MODULE_REGISTER(brcm_bcm2712, CONFIG_SOC_LOG_LEVEL);

int pinctrl_configure_pins(const pinctrl_soc_pin_t *pins, uint8_t pin_cnt, uintptr_t reg)
{
	int ret = 0;

	ARG_UNUSED(reg);

	for (uint8_t i = 0U; i < pin_cnt; i++) {
		if (IS_ENABLED(CONFIG_PINCTRL_BCM2712) && pins[i].kind == BCM2712_PINCTRL_SOC) {
			ret = brcm_bcm2712_pinctrl_configure_pin(&pins[i].brcm_bcm2712_pinctrl);

			if (ret != 0) {
				break;
			}
		} else if (IS_ENABLED(CONFIG_PINCTRL_RP1) && pins[i].kind == BCM2712_PINCTRL_RP1) {
			ret = raspberrypi_rp1_pinctrl_configure_pin(
				&pins[i].raspberrypi_rp1_pinctrl);

			if (ret != 0) {
				break;
			}
		} else {
			LOG_ERR("Unsupported pin controller type %d", pins[i].kind);
			return -ENOTSUP;
		}
	}

	return ret;
}
