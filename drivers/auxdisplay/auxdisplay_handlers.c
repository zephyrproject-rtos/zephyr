/*
 * Copyright (c) 2022-2023 Jamie McCrae
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/auxdisplay.h>
#include <zephyr/internal/syscall_handler.h>

static inline int z_vrfy_auxdisplay_display_on(const struct device *dev)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, display_on));
	return z_impl_auxdisplay_display_on(dev);
}
#include <zephyr/syscalls/auxdisplay_display_on_mrsh.c>

static inline int z_vrfy_auxdisplay_display_off(const struct device *dev)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, display_off));
	return z_impl_auxdisplay_display_off(dev);
}
#include <zephyr/syscalls/auxdisplay_display_off_mrsh.c>

static inline int z_vrfy_auxdisplay_cursor_set_enabled(const struct device *dev, bool enabled)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, cursor_set_enabled));
	return z_impl_auxdisplay_cursor_set_enabled(dev, enabled);
}
#include <zephyr/syscalls/auxdisplay_cursor_set_enabled_mrsh.c>

static inline int z_vrfy_auxdisplay_position_blinking_set_enabled(const struct device *dev,
								  bool enabled)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, position_blinking_set_enabled));
	return z_impl_auxdisplay_position_blinking_set_enabled(dev, enabled);
}
#include <zephyr/syscalls/auxdisplay_position_blinking_set_enabled_mrsh.c>

static inline int z_vrfy_auxdisplay_cursor_shift_set(const struct device *dev, uint8_t direction,
						     bool display_shift)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, cursor_shift_set));
	return z_impl_auxdisplay_cursor_shift_set(dev, direction, display_shift);
}
#include <zephyr/syscalls/auxdisplay_cursor_shift_set_mrsh.c>

static inline int z_vrfy_auxdisplay_cursor_position_set(const struct device *dev,
							enum auxdisplay_position type,
							int16_t x, int16_t y)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, cursor_position_set));
	return z_impl_auxdisplay_cursor_position_set(dev, type, x, y);
}
#include <zephyr/syscalls/auxdisplay_cursor_position_set_mrsh.c>

static inline int z_vrfy_auxdisplay_cursor_position_get(const struct device *dev, int16_t *x,
							int16_t *y)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, cursor_position_get));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(x, sizeof(int16_t)));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(y, sizeof(int16_t)));
	return z_impl_auxdisplay_cursor_position_get(dev, x,  y);
}
#include <zephyr/syscalls/auxdisplay_cursor_position_get_mrsh.c>

static inline int z_vrfy_auxdisplay_display_position_set(const struct device *dev,
							 enum auxdisplay_position type,
							 int16_t x, int16_t y)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, display_position_set));
	return z_impl_auxdisplay_display_position_set(dev, type, x, y);
}
#include <zephyr/syscalls/auxdisplay_display_position_set_mrsh.c>

static inline int z_vrfy_auxdisplay_display_position_get(const struct device *dev, int16_t *x,
							 int16_t *y)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, display_position_get));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(x, sizeof(int16_t)));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(y, sizeof(int16_t)));
	return z_impl_auxdisplay_display_position_get(dev, x, y);
}
#include <zephyr/syscalls/auxdisplay_display_position_get_mrsh.c>

static inline int z_vrfy_auxdisplay_capabilities_get(const struct device *dev,
						struct auxdisplay_capabilities *capabilities)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, capabilities_get));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(capabilities, sizeof(struct auxdisplay_capabilities)));
	return z_impl_auxdisplay_capabilities_get(dev, capabilities);
}
#include <zephyr/syscalls/auxdisplay_capabilities_get_mrsh.c>

static inline int z_vrfy_auxdisplay_clear(const struct device *dev)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, clear));
	return z_impl_auxdisplay_clear(dev);
}
#include <zephyr/syscalls/auxdisplay_clear_mrsh.c>

static inline int z_vrfy_auxdisplay_brightness_get(const struct device *dev,
						   uint8_t *brightness)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, brightness_get));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(brightness, sizeof(uint8_t)));
	return z_impl_auxdisplay_brightness_get(dev, brightness);
}
#include <zephyr/syscalls/auxdisplay_brightness_get_mrsh.c>

static inline int z_vrfy_auxdisplay_brightness_set(const struct device *dev,
						   uint8_t brightness)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, brightness_set));
	return z_impl_auxdisplay_brightness_set(dev, brightness);
}
#include <zephyr/syscalls/auxdisplay_brightness_set_mrsh.c>

static inline int z_vrfy_auxdisplay_backlight_get(const struct device *dev,
						  uint8_t *backlight)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, backlight_get));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(backlight, sizeof(uint8_t)));
	return z_impl_auxdisplay_backlight_get(dev, backlight);
}
#include <zephyr/syscalls/auxdisplay_backlight_get_mrsh.c>

static inline int z_vrfy_auxdisplay_backlight_set(const struct device *dev,
						  uint8_t backlight)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, backlight_set));
	return z_impl_auxdisplay_backlight_set(dev, backlight);
}
#include <zephyr/syscalls/auxdisplay_backlight_set_mrsh.c>

static inline int z_vrfy_auxdisplay_is_busy(const struct device *dev)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, is_busy));
	return z_impl_auxdisplay_is_busy(dev);
}
#include <zephyr/syscalls/auxdisplay_is_busy_mrsh.c>

static inline int z_vrfy_auxdisplay_custom_character_set(const struct device *dev,
							 struct auxdisplay_character *character)
{
	struct auxdisplay_character character_copy;
	struct auxdisplay_capabilities capabilities;
	int ret;

	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, custom_character_set));

	/* Copy the descriptor in so the embedded pixel-data pointer cannot be
	 * changed after it is validated, then bound that pointer to the custom
	 * character size the driver will read.
	 */
	K_OOPS(k_usermode_from_copy(&character_copy, character,
				    sizeof(struct auxdisplay_character)));

	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, capabilities_get));
	K_OOPS(z_impl_auxdisplay_capabilities_get(dev, &capabilities));
	K_OOPS(K_SYSCALL_MEMORY_READ(character_copy.data,
				     (size_t)capabilities.custom_character_width *
				     capabilities.custom_character_height));

	ret = z_impl_auxdisplay_custom_character_set(dev, &character_copy);

	/* character_code is an output field written by the driver. */
	K_OOPS(k_usermode_to_copy(&character->character_code,
				  &character_copy.character_code,
				  sizeof(character->character_code)));

	return ret;
}
#include <zephyr/syscalls/auxdisplay_custom_character_set_mrsh.c>

static inline int z_vrfy_auxdisplay_write(const struct device *dev, const uint8_t *data,
					  uint16_t len)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, write));
	K_OOPS(K_SYSCALL_MEMORY_READ(data, len));
	return z_impl_auxdisplay_write(dev, data, len);
}
#include <zephyr/syscalls/auxdisplay_write_mrsh.c>

static inline int z_vrfy_auxdisplay_custom_command(const struct device *dev,
						   struct auxdisplay_custom_data *data)
{
	struct auxdisplay_custom_data data_copy;

	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, custom_command));

	/* Copy the descriptor in so the embedded command pointer cannot be
	 * changed after validation, then bound that pointer to its length.
	 */
	K_OOPS(k_usermode_from_copy(&data_copy, data,
				    sizeof(struct auxdisplay_custom_data)));
	K_OOPS(K_SYSCALL_MEMORY_READ(data_copy.data, data_copy.len));

	return z_impl_auxdisplay_custom_command(dev, &data_copy);
}
#include <zephyr/syscalls/auxdisplay_custom_command_mrsh.c>

static inline int z_vrfy_auxdisplay_custom_indicator_set(const struct device *dev,
							 uint8_t index, bool enable)
{
	K_OOPS(K_SYSCALL_DRIVER_AUXDISPLAY(dev, custom_indicator_set));
	return z_impl_auxdisplay_custom_indicator_set(dev, index, enable);
}
#include <zephyr/syscalls/auxdisplay_custom_indicator_set_mrsh.c>
