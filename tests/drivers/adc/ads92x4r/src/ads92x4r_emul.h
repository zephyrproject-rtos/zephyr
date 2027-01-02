/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_ADS92X4R_EMUL_H_
#define TESTS_ADS92X4R_EMUL_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/gpio.h>

/** How many register writes are remembered. */
#define ADS92X4R_EMUL_LOG_SIZE 16

struct ads92x4r_emul_config {
	struct gpio_dt_spec convst_gpio;
};

/** State of a simulated ADS92x4R. */
struct ads92x4r_emul_data {
	/** Registers 0h to 7h. */
	uint8_t reg[8];
	/** Output data word of ADC_A, sent on SDO-0A in every frame. */
	uint16_t word;
	/** Every register write as (address << 8) | data, oldest first. */
	uint16_t written[ADS92X4R_EMUL_LOG_SIZE];
	size_t writes;
	/** NOP0 frames: conversion results read. */
	size_t reads;
	/** Frames sent with CONVST low, or not in SPI mode 0 with 16 bits. */
	size_t bad_frames;
};

#endif /* TESTS_ADS92X4R_EMUL_H_ */
