/*
 * Copyright 2026 Testo SE & Co. KGaA
 * SPDX-License-Identifier: Apache-2.0
 *
 * Register map based on MP2733GQC datasheet Rev.1.1 (5/18/2023)
 */

#ifndef ZEPHYR_DRIVERS_MFD_MP2733_H_
#define ZEPHYR_DRIVERS_MFD_MP2733_H_

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/mfd/mp2733.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

/*===========================================================================*
 * REG00h (0x00): Input Current Limit                                        *
 *===========================================================================*/
#define MP2733_REG00_INPUT_LIMIT 0x00
#define MP2733_EN_HIZ            BIT(7)
#define MP2733_EN_LIM            BIT(6)
#define MP2733_IIN_LIM_MASK      GENMASK(5, 0)
#define MP2733_IIN_LIM_OFFSET_UA 100000
#define MP2733_IIN_LIM_STEP_UA   50000
#define MP2733_IIN_LIM_MIN_UA    100000
#define MP2733_IIN_LIM_MAX_UA    3250000

/*===========================================================================*
 * REG01h (0x01): Input Voltage Regulation                                   *
 *===========================================================================*/
#define MP2733_REG01_INPUT_VREG  0x01
#define MP2733_REGISTER_RESET    BIT(7)
#define MP2733_VIN_MIN_MASK      GENMASK(6, 0)
#define MP2733_VIN_MIN_OFFSET_UV 3700000
#define MP2733_VIN_MIN_STEP_UV   100000
#define MP2733_VIN_MIN_MIN_UV    3700000
#define MP2733_VIN_MIN_MAX_UV    15200000

/*===========================================================================*
 * REG02h (0x02): NTC Configuration and Thermal Regulation                   *
 *===========================================================================*/
#define MP2733_REG02_NTC       0x02
#define MP2733_NTC_TSM_DLY     BIT(7)
#define MP2733_NTC_TYPE        BIT(6)
#define MP2733_NTC_EN_OTG      BIT(5)
#define MP2733_NTC_EN_CHG      BIT(4)
#define MP2733_NTC_TJ_REG_MASK GENMASK(3, 2)
#define MP2733_NTC_OPTION      BIT(1)
#define MP2733_NTC_AICO_EN     BIT(0)

/*===========================================================================*
 * REG03h (0x03): ADC Control and OTG Configuration                          *
 *===========================================================================*/
#define MP2733_REG03_ADC_OTG      0x03
#define MP2733_ADC_START          BIT(7)
#define MP2733_ADC_RATE           BIT(6)
#define MP2733_OTG_VIN_DSCHG_MASK GENMASK(5, 3)
#define MP2733_OTG_IIN_DSCHG_MASK GENMASK(2, 0)

/*===========================================================================*
 * REG04h (0x04): Charge Control and VSYS Configuration                      *
 *===========================================================================*/
#define MP2733_REG04_CHG_CTRL        0x04
#define MP2733_CTRL4_BAT_LOADEN      BIT(7)
#define MP2733_CTRL4_STAT_EN         BIT(6)
#define MP2733_CTRL4_CHG_CONFIG_MASK GENMASK(5, 4)
#define MP2733_CTRL4_CHG_DISABLE     0
#define MP2733_CTRL4_CHG_ENABLE      BIT(4)
#define MP2733_CTRL4_CHG_OTG         (BIT(5) | BIT(4))
#define MP2733_CTRL4_VSYS_MIN_MASK   GENMASK(3, 1)
#define MP2733_CTRL4_VTRACK          BIT(0)

/*===========================================================================*
 * REG05h (0x05): Charge Current Configuration                               *
 *===========================================================================*/
#define MP2733_REG05_CHG_CURRENT 0x05
#define MP2733_ICC_VBATT_PRE     BIT(7)
#define MP2733_ICC_MASK          GENMASK(6, 0)
#define MP2733_ICC_OFFSET_UA     320000
#define MP2733_ICC_STEP_UA       40000
#define MP2733_ICC_MIN_UA        320000
#define MP2733_ICC_MAX_UA        4520000

/*===========================================================================*
 * REG06h (0x06): Pre-Charge and Termination Current                         *
 *===========================================================================*/
#define MP2733_REG06_PRECHG_TERM 0x06
#define MP2733_IPRE_MASK         GENMASK(7, 4)
#define MP2733_IPRE_OFFSET_UA    150000
#define MP2733_IPRE_STEP_UA      40000
#define MP2733_IPRE_MIN_UA       150000
#define MP2733_IPRE_MAX_UA       750000
#define MP2733_ITERM_MASK        GENMASK(3, 0)
#define MP2733_ITERM_OFFSET_UA   120000
#define MP2733_ITERM_STEP_UA     40000
#define MP2733_ITERM_MIN_UA      120000
#define MP2733_ITERM_MAX_UA      720000

/*===========================================================================*
 * REG07h (0x07): Charge Voltage Regulation                                  *
 *===========================================================================*/
#define MP2733_REG07_CHG_VOLTAGE   0x07
#define MP2733_VBATT_REG_MASK      GENMASK(7, 1)
#define MP2733_VBATT_REG_OFFSET_UV 3400000
#define MP2733_VBATT_REG_STEP_UV   10000
#define MP2733_VBATT_REG_MIN_UV    3400000
#define MP2733_VBATT_REG_MAX_UV    4670000
#define MP2733_VRECH               BIT(0)

/*===========================================================================*
 * REG08h (0x08): Timer Configuration                                        *
 *===========================================================================*/
#define MP2733_REG08_TIMER         0x08
#define MP2733_TIMER_EN_TERM       BIT(7)
#define MP2733_TIMER_EN_ADC_DSG    BIT(6)
#define MP2733_TIMER_WATCHDOG_MASK GENMASK(5, 4)
#define MP2733_TIMER_WDT_DIS       0
#define MP2733_TIMER_WDT_40S       BIT(4)
#define MP2733_TIMER_WDT_80S       BIT(5)
#define MP2733_TIMER_WDT_160S      (BIT(5) | BIT(4))
#define MP2733_TIMER_WDT_RESET     BIT(3)
#define MP2733_TIMER_CHG_TMR_MASK  GENMASK(2, 1)
#define MP2733_TIMER_EN            BIT(0)

/*===========================================================================*
 * REG09h (0x09): Bandgap Setting (most bits reserved)                       *
 *===========================================================================*/
#define MP2733_REG09_BANDGAP 0x09
#define MP2733_BG_EN         BIT(3)

/*===========================================================================*
 * REG0Ah (0x0A): BATTFET Configuration                                      *
 *===========================================================================*/
#define MP2733_REG0A_BATTFET 0x0A

/*===========================================================================*
 * REG0Bh (0x0B): INT Mask and USB Detection                                 *
 *===========================================================================*/
#define MP2733_REG0B_INT_USB          0x0B
#define MP2733_INT_SAFETY_TIMER       BIT(7)
#define MP2733_INT_BAT_FAULT          BIT(6)
#define MP2733_INT_MASK_MASK          GENMASK(7, 6)
#define MP2733_INT_USB_DET_EN         BIT(5)
#define MP2733_INT_USB_FAST_CHG_MASK  GENMASK(2, 1)
#define MP2733_INT_USB_FAST_CHG_RESET BIT(0)

/*===========================================================================*
 * REG0Ch (0x0C): Status Indicator                                           *
 *===========================================================================*/
#define MP2733_REG0C_STATUS          0x0C
#define MP2733_STAT_VIN_STAT_MASK    GENMASK(7, 5)
#define MP2733_STAT_VIN_NO_INPUT     0
#define MP2733_STAT_VIN_UNKNOWN      1
#define MP2733_STAT_VIN_APPLE_1A     2
#define MP2733_STAT_VIN_APPLE_2P1A   3
#define MP2733_STAT_VIN_APPLE_2P4A   4
#define MP2733_STAT_VIN_SDP          5
#define MP2733_STAT_VIN_CDP          6
#define MP2733_STAT_VIN_DCP          7
#define MP2733_STAT_CHG_STAT_MASK    GENMASK(4, 3)
#define MP2733_STAT_CHG_NOT_CHARGING 0
#define MP2733_STAT_CHG_TRICKLE      1
#define MP2733_STAT_CHG_CC           2
#define MP2733_STAT_CHG_DONE         3
#define MP2733_STAT_NTC_FLOAT        BIT(2)
#define MP2733_STAT_THERM_REG        BIT(1)
#define MP2733_STAT_VSYS_MIN         BIT(0)

/*===========================================================================*
 * REG0Dh (0x0D): Fault Indicator                                            *
 *===========================================================================*/
#define MP2733_REG0D_FAULT      0x0D
#define MP2733_FAULT_WATCHDOG   BIT(7)
#define MP2733_FAULT_OTG        BIT(6)
#define MP2733_FAULT_INPUT      BIT(5)
#define MP2733_FAULT_TSHUT      BIT(4)
#define MP2733_FAULT_BAT        BIT(3)
#define MP2733_FAULT_NTC_MASK   GENMASK(2, 0)
#define MP2733_FAULT_NTC_NORMAL 0
#define MP2733_FAULT_NTC_WARM   2
#define MP2733_FAULT_NTC_COOL   3
#define MP2733_FAULT_NTC_COLD   5
#define MP2733_FAULT_NTC_HOT    6

/*===========================================================================*
 * REG0Eh (0x0E): Battery Voltage ADC                                        *
 *===========================================================================*/
#define MP2733_REG0E_VBAT_ADC 0x0E
#define MP2733_VBAT_ADC_STEP_UV 20000

/*===========================================================================*
 * REG0Fh (0x0F): System Voltage ADC                                         *
 *===========================================================================*/
#define MP2733_REG0F_VSYS_ADC 0x0F

/*===========================================================================*
 * REG10h (0x10): NTC Voltage ADC                                            *
 *===========================================================================*/
#define MP2733_REG10_NTC_ADC 0x10

/*===========================================================================*
 * REG11h (0x11): Input Voltage ADC                                          *
 *===========================================================================*/
#define MP2733_REG11_VIN_ADC 0x11
#define MP2733_VIN_ADC_STEP_UV 60000

/*===========================================================================*
 * REG12h (0x12): Charge Current ADC                                         *
 *===========================================================================*/
#define MP2733_REG12_ICHG_ADC 0x12
#define MP2733_ICHG_ADC_STEP_UA 17500

/*===========================================================================*
 * REG13h (0x13): Input Current ADC                                          *
 *===========================================================================*/
#define MP2733_REG13_IIN_ADC 0x13
#define MP2733_IIN_ADC_STEP_UA 13300

/*===========================================================================*
 * REG14h (0x14): Power Management Status                                    *
 *===========================================================================*/
#define MP2733_REG14_PM_STATUS 0x14

/*===========================================================================*
 * REG15h (0x15): DPM Mask                                                   *
 *===========================================================================*/
#define MP2733_REG15_DPM_MASK 0x15

/*===========================================================================*
 * REG16h (0x16): JEITA Configuration                                        *
 *===========================================================================*/
#define MP2733_REG16_JEITA 0x16

/*===========================================================================*
 * REG17h (0x17): Safety Timer Status                                        *
 *===========================================================================*/
#define MP2733_REG17_SAFETY_TIMER    0x17
#define MP2733_ST17_SAFETY_TIMER_EXP BIT(7)
#define MP2733_ST17_FAST_CHG_ADAPTER BIT(6)
#define MP2733_ST17_OTG              BIT(5)

/* Timeout for I2C operations */
#define MP2733_TIMEOUT_MS 50

/*---------------------------------------------------------------------------*
 * Config and data structures                                                *
 *---------------------------------------------------------------------------*/

struct mfd_mp2733_config {
	struct i2c_dt_spec i2c;
	struct gpio_dt_spec int_gpio;
	uint32_t enable_safety_timer;
	uint32_t watchdog_timeout_ms;
	uint32_t adc_mode;
};

struct mfd_mp2733_data {
	const struct device *dev;
	struct k_mutex lock;
	struct gpio_callback gpio_cb;
	struct k_work int_routine_work;
	mfd_mp2733_int_notify_t int_notify;
};

/*---------------------------------------------------------------------------*
 * Register access functions (exported for child drivers)                    *
 *---------------------------------------------------------------------------*/

/**
 * @brief Read a single register from the MP2733.
 *
 * @param dev MP2733 MFD device
 * @param reg Register address
 * @param[out] val Register value
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_reg_read(const struct device *dev, uint8_t reg, uint8_t *val);

/**
 * @brief Write a single register to the MP2733.
 *
 * @param dev MP2733 MFD device
 * @param reg Register address
 * @param val Value to write
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_reg_write(const struct device *dev, uint8_t reg, uint8_t val);

/**
 * @brief Update selected bits in a register (read-modify-write).
 *
 * Protected by a mutex so that child devices and public API functions
 * can safely update shared registers.
 *
 * @param dev MP2733 MFD device
 * @param reg Register address
 * @param mask Mask of bits to update
 * @param val New value of the bits (already shifted into the mask position)
 *
 * @retval 0 on success
 * @retval <0 on I2C failure
 */
int mfd_mp2733_reg_update(const struct device *dev, uint8_t reg, uint8_t mask,
			   uint8_t val);

#endif /* ZEPHYR_DRIVERS_MFD_MP2733_H_ */
