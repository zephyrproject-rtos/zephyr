/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

/* GPIO controller of the codec reset pins whose calls can be made to fail */

/* Return value of every later pin configuration, 0 for success */
void fake_gpio_set_configure_ret(int ret);

/* Return value of every later pin write, 0 for success */
void fake_gpio_set_write_ret(int ret);

/* Undo both and drive every pin low */
void fake_gpio_reset(void);
