/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_BAO1X_PINCTRL_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_BAO1X_PINCTRL_H_

/* Ports of the IOX */
#define BAO1X_PORT_A 0
#define BAO1X_PORT_B 1
#define BAO1X_PORT_C 2
#define BAO1X_PORT_D 3
#define BAO1X_PORT_E 4
#define BAO1X_PORT_F 5

/* Functions of a pin: GPIO, one of three alternate functions, or a pin of the BIO */
#define BAO1X_FUNC_GPIO 0
#define BAO1X_FUNC_AF1  1
#define BAO1X_FUNC_AF2  2
#define BAO1X_FUNC_AF3  3
#define BAO1X_FUNC_BIO  4

/*
 * A pin and its function. Pin n of port B is pin n of the BIO, and pin n of port C is
 * pin 16 + n of the BIO.
 */
#define BAO1X_PINMUX(port, pin, func) (((func) << 8) | ((port) << 4) | (pin))

#define BAO1X_PINMUX_PIN(pinmux)  ((pinmux) & 0xf)
#define BAO1X_PINMUX_PORT(pinmux) (((pinmux) >> 4) & 0xf)
#define BAO1X_PINMUX_FUNC(pinmux) (((pinmux) >> 8) & 0xf)

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_BAO1X_PINCTRL_H_ */
