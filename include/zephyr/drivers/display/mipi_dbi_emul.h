/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Backend API of the emulated MIPI DBI panel
 * @ingroup mipi_dbi_emul
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_DISPLAY_MIPI_DBI_EMUL_H_
#define ZEPHYR_INCLUDE_DRIVERS_DISPLAY_MIPI_DBI_EMUL_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Emulated MIPI DBI panel backend API
 * @defgroup mipi_dbi_emul Emulated MIPI DBI panel
 * @ingroup io_emulators
 * @ingroup display_interface
 * @{
 */

/** @brief Color of a pixel as the screen shows it */
struct mipi_dbi_emul_color {
	/** Red component */
	uint8_t red;
	/** Green component */
	uint8_t green;
	/** Blue component */
	uint8_t blue;
};

/**
 * @brief Get a pixel of the screen
 *
 * The position is one of the screen in its own orientation, whatever the
 * address mode of the controller.
 *
 * @param dev Emulated MIPI DBI panel
 * @param x Column of the screen
 * @param y Row of the screen
 * @param color Color of the pixel
 *
 * @retval 0 Success
 * @retval -EINVAL The position is outside the screen
 */
int mipi_dbi_emul_get_pixel(const struct device *dev, uint16_t x, uint16_t y,
			    struct mipi_dbi_emul_color *color);

/**
 * @brief Check whether the screen is lit
 *
 * @param dev Emulated MIPI DBI panel
 *
 * @retval true The display is on and the controller is out of sleep
 * @retval false The screen is dark
 */
bool mipi_dbi_emul_is_lit(const struct device *dev);

/**
 * @brief Make the transfers to the panel fail
 *
 * While set, every transfer to the panel fails with -EIO and leaves the panel
 * as it is.
 *
 * @param dev Emulated MIPI DBI panel
 * @param fail Whether the transfers fail
 */
void mipi_dbi_emul_set_bus_error(const struct device *dev, bool fail);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_DISPLAY_MIPI_DBI_EMUL_H_ */
