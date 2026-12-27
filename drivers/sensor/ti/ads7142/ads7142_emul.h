/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * I2C emulator for the TI ADS7142.
 *
 * Register addresses are taken from the datasheet independently of the
 * driver, so a wrong define in the driver shows up as a failing test.
 *
 * The emulator does not convert on its own. Tests set the input codes and
 * call ads7142_emul_convert() to run one conversion cycle; this keeps the
 * window comparator tests deterministic.
 */

#ifndef ADS7142_EMUL_H_
#define ADS7142_EMUL_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/drivers/emul.h>

/* Register map (datasheet register map table) */
#define ADS7142_EMUL_REG_ALERT_LOW_FLAGS    0x0C
#define ADS7142_EMUL_REG_ALERT_HIGH_FLAGS   0x0E
#define ADS7142_EMUL_REG_DEVICE_RESET       0x14
#define ADS7142_EMUL_REG_OFFSET_CAL         0x15
#define ADS7142_EMUL_REG_WKEY               0x17
#define ADS7142_EMUL_REG_OSC_SEL            0x18
#define ADS7142_EMUL_REG_NCLK_SEL           0x19
#define ADS7142_EMUL_REG_OPMODE_SEL         0x1C
#define ADS7142_EMUL_REG_START_SEQUENCE     0x1E
#define ADS7142_EMUL_REG_ABORT_SEQUENCE     0x1F
#define ADS7142_EMUL_REG_AUTO_SEQ_CHEN      0x20
#define ADS7142_EMUL_REG_CHANNEL_INPUT_CFG  0x24
#define ADS7142_EMUL_REG_DATA_BUFFER_OPMODE 0x2C
#define ADS7142_EMUL_REG_ALERT_CHEN         0x34
#define ADS7142_EMUL_REG_ALERT_DWC_EN       0x37
#define ADS7142_EMUL_REG_DWC_HTH_CH0_LSB    0x38
#define ADS7142_EMUL_REG_DWC_HTH_CH0_MSB    0x39
#define ADS7142_EMUL_REG_DWC_LTH_CH0_LSB    0x3A
#define ADS7142_EMUL_REG_DWC_LTH_CH0_MSB    0x3B
#define ADS7142_EMUL_REG_DWC_HTH_CH1_LSB    0x3C
#define ADS7142_EMUL_REG_DWC_HTH_CH1_MSB    0x3D
#define ADS7142_EMUL_REG_DWC_LTH_CH1_LSB    0x3E
#define ADS7142_EMUL_REG_DWC_LTH_CH1_MSB    0x3F
#define ADS7142_EMUL_REG_DWC_HYS_CH0        0x40
#define ADS7142_EMUL_REG_DWC_HYS_CH1        0x41
#define ADS7142_EMUL_NUM_REGS               0x42

/* OPMODE_SEL values */
#define ADS7142_EMUL_OPMODE_MANUAL_CH0      0x00
#define ADS7142_EMUL_OPMODE_MANUAL_AUTO_SEQ 0x04
#define ADS7142_EMUL_OPMODE_AUTONOMOUS      0x06

/* DATA_BUFFER_OPMODE values */
#define ADS7142_EMUL_BUFFER_PRE_ALERT 0x04

/** Counts of command writes seen by the emulator. */
struct ads7142_emul_counters {
	uint32_t seq_starts;
	uint32_t seq_aborts;
	uint32_t resets;
	uint32_t offcals;
	uint32_t data_reads;
};

/** Set the 12-bit input code of channel @p ch (0 or 1). Does not convert. */
void ads7142_emul_set_input(const struct emul *target, uint8_t ch, uint16_t code);

/**
 * Run one conversion cycle. In autonomous mode with a running sequence this
 * evaluates the window comparator, latches the flags, stops the sequence
 * (pre-alert buffer mode) and asserts ALERT.
 */
void ads7142_emul_convert(const struct emul *target);

/** Register value as the host would read it (flag registers included). */
uint8_t ads7142_emul_reg(const struct emul *target, uint8_t reg);

/** True while a sequence is running (between START and ABORT/alert stop). */
bool ads7142_emul_running(const struct emul *target);

/** True while any alert flag is latched, i.e. ALERT is driven low. */
bool ads7142_emul_alert_active(const struct emul *target);

void ads7142_emul_get_counters(const struct emul *target, struct ads7142_emul_counters *cnt);
void ads7142_emul_clear_counters(const struct emul *target);

#endif /* ADS7142_EMUL_H_ */
