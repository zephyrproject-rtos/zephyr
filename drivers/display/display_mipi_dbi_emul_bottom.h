/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 *
 * "Bottom" of the emulated MIPI DBI panel.
 * When built with the native_simulator this will be built in the runner context,
 * that is, with the host C library, and with the host include paths.
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_DISPLAY_MIPI_DBI_EMUL_BOTTOM_H_
#define ZEPHYR_DRIVERS_DISPLAY_DISPLAY_MIPI_DBI_EMUL_BOTTOM_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Note: None of these are public interfaces. But internal to the emulated MIPI DBI panel */

struct mipi_dbi_emul_bottom {
	void *window;
	void *renderer;
	void *texture;
};

/* Open a window for a screen of width x height pixels. Mouse events of the window carry dev */
int mipi_dbi_emul_init_bottom(struct mipi_dbi_emul_bottom *bottom, const char *title,
			      const void *dev, uint16_t width, uint16_t height, uint16_t zoom_pct);

/* Take every row of the screen as BGRA pixels */
void mipi_dbi_emul_update_bottom(struct mipi_dbi_emul_bottom *bottom, const void *rows,
				 uint16_t width);

/* Show the screen, or a dark screen when it is not lit */
void mipi_dbi_emul_show_bottom(struct mipi_dbi_emul_bottom *bottom, bool lit);

void mipi_dbi_emul_cleanup_bottom(struct mipi_dbi_emul_bottom *bottom);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_DISPLAY_DISPLAY_MIPI_DBI_EMUL_BOTTOM_H_ */
