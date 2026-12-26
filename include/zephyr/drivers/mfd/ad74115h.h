/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Register access to the Analog Devices AD74115H for its child drivers.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MFD_AD74115H_H_
#define ZEPHYR_INCLUDE_DRIVERS_MFD_AD74115H_H_

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup mfd_ad74115h MFD AD74115H interface
 * @ingroup mfd_interfaces
 * @{
 */

/** ADC configuration register */
#define AD74115H_REG_ADC_CONFIG              0x02U
/** Conversion rate of ADC conversion 2 (CONV2_RATE) */
#define AD74115H_ADC_CONFIG_CONV2_RATE_MASK  GENMASK(15, 13)
/** Conversion rate of ADC conversion 1 (CONV1_RATE) */
#define AD74115H_ADC_CONFIG_CONV1_RATE_MASK  GENMASK(12, 10)
/** Input range of ADC conversion 2 (CONV2_RANGE) */
#define AD74115H_ADC_CONFIG_CONV2_RANGE_MASK GENMASK(9, 7)
/** Input range of ADC conversion 1 (CONV1_RANGE) */
#define AD74115H_ADC_CONFIG_CONV1_RANGE_MASK GENMASK(6, 4)
/** Input node of ADC conversion 1 (CONV1_MUX) */
#define AD74115H_ADC_CONFIG_CONV1_MUX_MASK   GENMASK(1, 0)

/** Digital input configuration register 2 */
#define AD74115H_REG_DIN_CONFIG2               0x05U
/** Fixed comparator threshold instead of one relative to AVDD (DIN_THRESH_MODE) */
#define AD74115H_DIN_CONFIG2_THRESH_MODE_FIXED BIT(7)
/** Comparator threshold code, 0 to 98 (COMP_THRESH) */
#define AD74115H_DIN_CONFIG2_COMP_THRESH_MASK  GENMASK(6, 0)

/** Output configuration register */
#define AD74115H_REG_OUTPUT_CONFIG               0x06U
/** -12 V to 12 V voltage output range instead of 0 V to 12 V (VOUT_RANGE) */
#define AD74115H_OUTPUT_CONFIG_VOUT_BIPOLAR      BIT(7)
/** Low sink and source current limits in the output functions (I_LIMIT) */
#define AD74115H_OUTPUT_CONFIG_CURRENT_LIMIT_LOW BIT(0)

/** 3-wire and 4-wire RTD configuration register */
#define AD74115H_REG_RTD3W4W_CONFIG          0x07U
/** 4-wire instead of 3-wire RTD measurement (RTD_MODE_SEL) */
#define AD74115H_RTD3W4W_CONFIG_4_WIRE       BIT(3)
/** RTD excitation current (RTD_CURRENT) */
#define AD74115H_RTD3W4W_CONFIG_CURRENT_MASK GENMASK(1, 0)

/** DAC code register */
#define AD74115H_REG_DAC_CODE  0x0BU
/** DAC code (DAC_CODE) */
#define AD74115H_DAC_CODE_MASK GENMASK(13, 0)

/** Configuration register of pin @p n, 0 to 3 for GPIO_A to GPIO_D */
#define AD74115H_REG_GPIO_CONFIG(n)      (0x35U + (n))
/** Input level of the pin (GPI_DATA) */
#define AD74115H_GPIO_CONFIG_GPI_DATA    BIT(5)
/** Output level of the pin (GPO_DATA) */
#define AD74115H_GPIO_CONFIG_GPO_DATA    BIT(4)
/** Weak pull-down of the pin (GP_WK_PD_EN) */
#define AD74115H_GPIO_CONFIG_PULL_DOWN   BIT(3)
/** Mode of the pin (GPIO_SELECT) */
#define AD74115H_GPIO_CONFIG_SELECT_MASK GENMASK(2, 0)

/** ADC conversion control register */
#define AD74115H_REG_ADC_CONV_CTRL 0x3BU
/** Conversion sequence: standby, single or continuous conversion (CONV_SEQ) */
#define AD74115H_ADC_CONV_SEQ_MASK GENMASK(13, 12)
/** Enable ADC conversion 1 (CONV1_EN) */
#define AD74115H_ADC_CONV1_EN      BIT(0)
/** Enable ADC conversion 2 (CONV2_EN) */
#define AD74115H_ADC_CONV2_EN      BIT(1)

/** Digital input comparator output register */
#define AD74115H_REG_DIN_COMP_OUT 0x40U
/** Debounced output of the digital input comparator (DIN_COMP_OUT) */
#define AD74115H_DIN_COMP_OUT     BIT(0)

/** Live status register */
#define AD74115H_REG_LIVE_STATUS 0x42U
/** ADC conversion result ready, write 1 to clear (ADC_DATA_RDY) */
#define AD74115H_ADC_DATA_RDY    BIT(3)

/** ADC conversion 1 result register */
#define AD74115H_REG_ADC_RESULT1 0x44U
/** ADC conversion 2 result register */
#define AD74115H_REG_ADC_RESULT2 0x46U

/**
 * @brief Read a register.
 *
 * @param dev AD74115H MFD device.
 * @param reg Register address.
 * @param[out] val Register value.
 *
 * @retval 0 Success.
 * @retval -EIO The response frame has a wrong CRC or register address.
 * @retval <0 SPI transfer error.
 */
int mfd_ad74115h_reg_read(const struct device *dev, uint8_t reg, uint16_t *val);

/**
 * @brief Write a register.
 *
 * @param dev AD74115H MFD device.
 * @param reg Register address.
 * @param val Register value.
 *
 * @retval 0 Success.
 * @retval <0 SPI transfer error.
 */
int mfd_ad74115h_reg_write(const struct device *dev, uint8_t reg, uint16_t val);

/**
 * @brief Update bits of a register.
 *
 * The read and the write are done without other register access in between.
 *
 * @param dev AD74115H MFD device.
 * @param reg Register address.
 * @param mask Bits to update.
 * @param val New value of the bits in @p mask.
 *
 * @retval 0 Success.
 * @retval -EIO The response frame of the read has a wrong CRC or register address.
 * @retval <0 SPI transfer error.
 */
int mfd_ad74115h_reg_update(const struct device *dev, uint8_t reg, uint16_t mask, uint16_t val);

/**
 * @brief Get the channel function the device was configured with.
 *
 * @param dev AD74115H MFD device.
 *
 * @return One of the AD74115H_CH_FUNC_* values of
 *         include/zephyr/dt-bindings/mfd/ad74115h.h.
 */
uint8_t mfd_ad74115h_ch_func(const struct device *dev);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MFD_AD74115H_H_ */
