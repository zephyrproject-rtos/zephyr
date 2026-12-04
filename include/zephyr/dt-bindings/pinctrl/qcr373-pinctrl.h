/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_QCR373_PINCTRL_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_QCR373_PINCTRL_H_

/* Function slot and peripheral instance for BFLB_PINMUX(). */
#define BFLB_PINMUX_FUN_INST_spi0  0x0001
#define BFLB_PINMUX_FUN_INST_spi1  0x0021
#define BFLB_PINMUX_FUN_INST_sf1   0x0022
#define BFLB_PINMUX_FUN_INST_i2c0  0x0005
#define BFLB_PINMUX_FUN_INST_i2c1  0x0025
#define BFLB_PINMUX_FUN_INST_i2c2  0x0046
#define BFLB_PINMUX_FUN_INST_uart0 0x0007
#define BFLB_PINMUX_FUN_INST_uart1 0x0027
#define BFLB_PINMUX_FUN_INST_uart2 0x0047
#define BFLB_PINMUX_FUN_INST_gpio  0x000b
#define BFLB_PINMUX_FUN_INST_irtx  0x000c
/* IR RX uses the GPIO function slot with a separate input selector. */
#define BFLB_PINMUX_FUN_INST_irrx  0x002b
#define BFLB_PINMUX_FUN_INST_pwm0  0x0010
#define BFLB_PINMUX_FUN_INST_pwm1  0x0030
#define BFLB_PINMUX_FUN_INST_jtag_ap 0x001a
#define BFLB_PINMUX_FUN_INST_clock_out0 0x001f

#define BFLB_PINMUX_SIGNAL_rts 0x00
#define BFLB_PINMUX_SIGNAL_cts 0x01
#define BFLB_PINMUX_SIGNAL_tx  0x02
#define BFLB_PINMUX_SIGNAL_rx  0x03

/* The pad matrix selects these signals by pin number. */
#define BFLB_PINMUX_SIGNAL_scl  0x00
#define BFLB_PINMUX_SIGNAL_sda  0x00
#define BFLB_PINMUX_SIGNAL_sclk 0x00
#define BFLB_PINMUX_SIGNAL_cs   0x00
#define BFLB_PINMUX_SIGNAL_mosi 0x00
#define BFLB_PINMUX_SIGNAL_miso 0x00
#define BFLB_PINMUX_SIGNAL_ch0  0x00
#define BFLB_PINMUX_SIGNAL_ch1  0x00
#define BFLB_PINMUX_SIGNAL_ch2  0x00
#define BFLB_PINMUX_SIGNAL_ch3  0x00
#define BFLB_PINMUX_SIGNAL_gpio 0x00
#define BFLB_PINMUX_SIGNAL_jtag 0x00

/* Analog pad configuration: pin number, analog mode, and function 10. */
#define QCR373_PINMUX_ANALOG(pin) (((pin) << 22) | (3U << 16) | (10U << 8))

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_PINCTRL_QCR373_PINCTRL_H_ */
