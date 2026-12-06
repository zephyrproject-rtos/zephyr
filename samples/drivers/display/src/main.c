/*
 * Copyright (c) 2019 Jan Van Winkel <jan.van_winkel@dxplore.eu>
 *
 * Based on ST7789V sample:
 * Copyright (c) 2019 Marc Reilly
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "display.h"

#ifdef CONFIG_AXS15231B
#include <zephyr/drivers/led.h>
#endif

int main(void)
{

#ifdef CONFIG_AXS15231B
	const struct device *backlight = DEVICE_DT_GET(DT_PARENT(DT_ALIAS(pwm_led0)));
	led_set_brightness(backlight, 0U, 30);
#endif

	return sample_display_draw();
}
