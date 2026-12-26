/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Frédéric Mahiant
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ST L6470 register map and application commands (datasheet DocID16737 Rev 7).
 */

#ifndef ZEPHYR_DRIVERS_STEPPER_ST_L6470_REG_H_
#define ZEPHYR_DRIVERS_STEPPER_ST_L6470_REG_H_

#include <zephyr/sys/util.h>

/* Register addresses (Table 9) */
#define L6470_REG_ABS_POS    0x01 /* 22 bit, R/WS */
#define L6470_REG_EL_POS     0x02 /*  9 bit, R/WS */
#define L6470_REG_MARK       0x03 /* 22 bit, R/WR */
#define L6470_REG_SPEED      0x04 /* 20 bit, R    */
#define L6470_REG_ACC        0x05 /* 12 bit, R/WS */
#define L6470_REG_DEC        0x06 /* 12 bit, R/WS */
#define L6470_REG_MAX_SPEED  0x07 /* 10 bit, R/WR */
#define L6470_REG_MIN_SPEED  0x08 /* 13 bit, R/WS */
#define L6470_REG_KVAL_HOLD  0x09 /*  8 bit, R/WR */
#define L6470_REG_KVAL_RUN   0x0A /*  8 bit, R/WR */
#define L6470_REG_KVAL_ACC   0x0B /*  8 bit, R/WR */
#define L6470_REG_KVAL_DEC   0x0C /*  8 bit, R/WR */
#define L6470_REG_INT_SPEED  0x0D /* 14 bit, R/WH */
#define L6470_REG_ST_SLP     0x0E /*  8 bit, R/WH */
#define L6470_REG_FN_SLP_ACC 0x0F /*  8 bit, R/WH */
#define L6470_REG_FN_SLP_DEC 0x10 /*  8 bit, R/WH */
#define L6470_REG_K_THERM    0x11 /*  4 bit, R/WR */
#define L6470_REG_ADC_OUT    0x12 /*  5 bit, R    */
#define L6470_REG_OCD_TH     0x13 /*  4 bit, R/WR */
#define L6470_REG_STALL_TH   0x14 /*  7 bit, R/WR */
#define L6470_REG_FS_SPD     0x15 /* 10 bit, R/WR */
#define L6470_REG_STEP_MODE  0x16 /*  8 bit, R/WH */
#define L6470_REG_ALARM_EN   0x17 /*  8 bit, R/WS */
#define L6470_REG_CONFIG     0x18 /* 16 bit, R/WH */
#define L6470_REG_STATUS     0x19 /* 16 bit, R    */
#define L6470_REG_MAX        L6470_REG_STATUS

/* Register reset values used as DT defaults and for the init probe */
#define L6470_CONFIG_RESET_VALUE 0x2E88

/* Application commands (Table 37) */
#define L6470_CMD_NOP          0x00
#define L6470_CMD_SET_PARAM    0x00 /* | register address */
#define L6470_CMD_GET_PARAM    0x20 /* | register address */
#define L6470_CMD_RUN          0x50 /* | DIR, 20 bit SPD */
#define L6470_CMD_STEP_CLOCK   0x58 /* | DIR */
#define L6470_CMD_MOVE         0x40 /* | DIR, 22 bit N_STEP */
#define L6470_CMD_GOTO         0x60 /* 22 bit ABS_POS */
#define L6470_CMD_GOTO_DIR     0x68 /* | DIR, 22 bit ABS_POS */
#define L6470_CMD_GO_UNTIL     0x82 /* | ACT << 3 | DIR, 20 bit SPD */
#define L6470_CMD_RELEASE_SW   0x92 /* | ACT << 3 | DIR */
#define L6470_CMD_GO_HOME      0x70
#define L6470_CMD_GO_MARK      0x78
#define L6470_CMD_RESET_POS    0xD8
#define L6470_CMD_RESET_DEVICE 0xC0
#define L6470_CMD_SOFT_STOP    0xB0
#define L6470_CMD_HARD_STOP    0xB8
#define L6470_CMD_SOFT_HIZ     0xA0
#define L6470_CMD_HARD_HIZ     0xA8
#define L6470_CMD_GET_STATUS   0xD0

#define L6470_DIR_FWD 1U
#define L6470_DIR_REV 0U

/* STATUS register (Table 34). Flags marked (L) are active low. */
#define L6470_STATUS_HIZ         BIT(0)
#define L6470_STATUS_BUSY        BIT(1) /* (L) */
#define L6470_STATUS_SW_F        BIT(2)
#define L6470_STATUS_SW_EVN      BIT(3)
#define L6470_STATUS_DIR         BIT(4)
#define L6470_STATUS_MOT_STATUS  GENMASK(6, 5)
#define L6470_STATUS_NOTPERF_CMD BIT(7)
#define L6470_STATUS_WRONG_CMD   BIT(8)
#define L6470_STATUS_UVLO        BIT(9)  /* (L) */
#define L6470_STATUS_TH_WRN      BIT(10) /* (L) */
#define L6470_STATUS_TH_SD       BIT(11) /* (L) */
#define L6470_STATUS_OCD         BIT(12) /* (L) */
#define L6470_STATUS_STEP_LOSS_A BIT(13) /* (L) */
#define L6470_STATUS_STEP_LOSS_B BIT(14) /* (L) */
#define L6470_STATUS_SCK_MOD     BIT(15)

/* MOT_STATUS values (Table 36) */
#define L6470_MOT_STATUS_STOPPED 0
#define L6470_MOT_STATUS_ACCEL   1
#define L6470_MOT_STATUS_DECEL   2
#define L6470_MOT_STATUS_CONST   3

/* STEP_MODE register (Table 17) */
#define L6470_STEP_MODE_STEP_SEL GENMASK(2, 0)
#define L6470_STEP_MODE_SYNC_SEL GENMASK(6, 4)
#define L6470_STEP_MODE_SYNC_EN  BIT(7)

/* MIN_SPEED register (Table 11) */
#define L6470_MIN_SPEED_MASK     GENMASK(11, 0)
#define L6470_MIN_SPEED_LSPD_OPT BIT(12)

/* CONFIG register (Table 22) */
#define L6470_CONFIG_OSC_SEL   GENMASK(2, 0)
#define L6470_CONFIG_EXT_CLK   BIT(3)
#define L6470_CONFIG_SW_MODE   BIT(4)
#define L6470_CONFIG_EN_VSCOMP BIT(5)
#define L6470_CONFIG_OC_SD     BIT(7)
#define L6470_CONFIG_POW_SR    GENMASK(9, 8)
#define L6470_CONFIG_F_PWM_DEC GENMASK(12, 10)
#define L6470_CONFIG_F_PWM_INT GENMASK(15, 13)

/* Field widths */
#define L6470_ABS_POS_BITS  22
#define L6470_N_STEP_MAX    (BIT(22) - 1)
#define L6470_SPEED_MAX     (BIT(20) - 1)
#define L6470_ACC_MAX       0xFFE /* 0xFFF is reserved (§9.1.5) */
#define L6470_MAX_SPEED_MAX (BIT(10) - 1)

#endif /* ZEPHYR_DRIVERS_STEPPER_ST_L6470_REG_H_ */
