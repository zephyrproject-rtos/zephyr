/*
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Continuous capture of the ADE9000 waveform buffer.
 */

#pragma once

#include <zephyr/device.h>

/**
 * @brief      Start the continuous capture of the PCF samples into the
 *             waveform buffer and the thread that reads every full half on
 *             the PAGE_FULL interrupt (IRQ0) and prints the rms values of
 *             the samples about once per second.
 * @param dev  ADE9000 device
 * @return     0 on success, negative errno of the sensor API otherwise
 */
int waveform_start(const struct device *dev);
