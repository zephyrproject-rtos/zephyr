/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 *
 * "Bottom" of the emulated MIPI DBI panel.
 * When built with the native_simulator this will be built in the runner context,
 * that is, with the host C library, and with the host include paths.
 */

#include <SDL.h>
#include <nsi_tracing.h>

#include "display_mipi_dbi_emul_bottom.h"

int mipi_dbi_emul_init_bottom(struct mipi_dbi_emul_bottom *bottom, const char *title,
			      const void *dev, uint16_t width, uint16_t height, uint16_t zoom_pct)
{
	bottom->window =
		SDL_CreateWindow(title, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
				 width * zoom_pct / 100, height * zoom_pct / 100, SDL_WINDOW_SHOWN);
	if (bottom->window == NULL) {
		nsi_print_warning("Failed to create SDL window %s: %s", title, SDL_GetError());
		return -1;
	}

	/* The SDL input drivers find the device of a window under this name */
	SDL_SetWindowData(bottom->window, "zephyr_display", (void *)dev);

	/* A software renderer can be used from any thread */
	bottom->renderer = SDL_CreateRenderer(bottom->window, -1, SDL_RENDERER_SOFTWARE);
	if (bottom->renderer == NULL) {
		nsi_print_warning("Failed to create SDL renderer: %s", SDL_GetError());
		return -1;
	}

	SDL_RenderSetLogicalSize(bottom->renderer, width, height);

	bottom->texture = SDL_CreateTexture(bottom->renderer, SDL_PIXELFORMAT_BGRA32,
					    SDL_TEXTUREACCESS_STATIC, width, height);
	if (bottom->texture == NULL) {
		nsi_print_warning("Failed to create SDL texture: %s", SDL_GetError());
		return -1;
	}

	return 0;
}

void mipi_dbi_emul_update_bottom(struct mipi_dbi_emul_bottom *bottom, const void *rows,
				 uint16_t width)
{
	SDL_UpdateTexture(bottom->texture, NULL, rows,
			  width * SDL_BYTESPERPIXEL(SDL_PIXELFORMAT_BGRA32));
}

void mipi_dbi_emul_show_bottom(struct mipi_dbi_emul_bottom *bottom, bool lit)
{
	SDL_SetRenderDrawColor(bottom->renderer, 0, 0, 0, SDL_ALPHA_OPAQUE);
	SDL_RenderClear(bottom->renderer);
	if (lit) {
		SDL_RenderCopy(bottom->renderer, bottom->texture, NULL, NULL);
	}
	SDL_RenderPresent(bottom->renderer);
}

void mipi_dbi_emul_cleanup_bottom(struct mipi_dbi_emul_bottom *bottom)
{
	if (bottom->texture != NULL) {
		SDL_DestroyTexture(bottom->texture);
		bottom->texture = NULL;
	}

	if (bottom->renderer != NULL) {
		SDL_DestroyRenderer(bottom->renderer);
		bottom->renderer = NULL;
	}

	if (bottom->window != NULL) {
		SDL_DestroyWindow(bottom->window);
		bottom->window = NULL;
	}
}
