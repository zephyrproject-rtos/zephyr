/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_INFINEON_TLE493D_W2B6_TLE493D_W2B6_REG_H_
#define ZEPHYR_DRIVERS_SENSOR_INFINEON_TLE493D_W2B6_TLE493D_W2B6_REG_H_

#include <zephyr/sys/util.h>

#define TLE493D_W2B6_REG_BX     0x00U
#define TLE493D_W2B6_REG_BY     0x01U
#define TLE493D_W2B6_REG_BZ     0x02U
#define TLE493D_W2B6_REG_TEMP   0x03U
#define TLE493D_W2B6_REG_BX2    0x04U
#define TLE493D_W2B6_REG_TEMP2  0x05U
#define TLE493D_W2B6_REG_DIAG   0x06U
#define TLE493D_W2B6_REG_XL     0x07U
#define TLE493D_W2B6_REG_XH     0x08U
#define TLE493D_W2B6_REG_YL     0x09U
#define TLE493D_W2B6_REG_YH     0x0AU
#define TLE493D_W2B6_REG_ZL     0x0BU
#define TLE493D_W2B6_REG_ZH     0x0CU
#define TLE493D_W2B6_REG_WU     0x0DU
#define TLE493D_W2B6_REG_TST    0x0EU
#define TLE493D_W2B6_REG_PH     0x0FU
#define TLE493D_W2B6_REG_CONFIG 0x10U
#define TLE493D_W2B6_REG_MOD1   0x11U
#define TLE493D_W2B6_REG_MOD2   0x13U
#define TLE493D_W2B6_REG_VER    0x16U

#define TLE493D_W2B6_BX_BXH_MASK      GENMASK(7, 0) /* X bits [11:4] */
#define TLE493D_W2B6_BY_BYH_MASK      GENMASK(7, 0) /* Y bits [11:4] */
#define TLE493D_W2B6_BZ_BZH_MASK      GENMASK(7, 0) /* Z bits [11:4] */
#define TLE493D_W2B6_TEMP_TEMPH_MASK  GENMASK(7, 0) /* temp bits [11:4] */
#define TLE493D_W2B6_BX2_BXL_MASK     GENMASK(7, 4) /* X bits [3:0] */
#define TLE493D_W2B6_BX2_BYL_MASK     GENMASK(3, 0) /* Y bits [3:0] */
#define TLE493D_W2B6_TEMP2_BZL_MASK   GENMASK(3, 0) /* Z bits [3:0] */
#define TLE493D_W2B6_TEMP2_TEMPL_MASK GENMASK(7, 6) /* temp bits [3:2] */

#define TLE493D_W2B6_WU_CP_PARITY_MASK  GENMASK(6, 0)
#define TLE493D_W2B6_TST_CP_PARITY_MASK GENMASK(5, 0)
#define TLE493D_W2B6_PH_CP_PARITY_MASK  GENMASK(5, 0)

#define TLE493D_W2B6_DIAG_P_MASK   BIT(7)        /* data parity */
#define TLE493D_W2B6_DIAG_FF_MASK  BIT(6)        /* mode parity valid */
#define TLE493D_W2B6_DIAG_CF_MASK  BIT(5)        /* config parity valid */
#define TLE493D_W2B6_DIAG_T        BIT(4)        /* test flag */
#define TLE493D_W2B6_DIAG_PD3      BIT(3)        /* conversion diagnostic */
#define TLE493D_W2B6_DIAG_PD0      BIT(2)        /* conversion diagnostic */
#define TLE493D_W2B6_DIAG_FRM_MASK GENMASK(1, 0) /* frame counter */

#define TLE493D_W2B6_CMD_TRIGGER_WRITE BIT(5)

#define TLE493D_W2B6_CONFIG_DT_MASK     BIT(7)
#define TLE493D_W2B6_CONFIG_AM_MASK     BIT(6)
#define TLE493D_W2B6_CONFIG_TRIG_MASK   GENMASK(5, 4) /* trigger */
#define TLE493D_W2B6_CONFIG_TRIG_R6     BIT(5)
#define TLE493D_W2B6_CONFIG_TRIG_R0     BIT(4)
#define TLE493D_W2B6_CONFIG_TRIG_NONE   0U
#define TLE493D_W2B6_CONFIG_X2_MASK     BIT(3) /* double sensitivity */
#define TLE493D_W2B6_CONFIG_TL_MAG_MASK GENMASK(2, 1)
#define TLE493D_W2B6_CONFIG_CP_MASK     BIT(0) /* config parity */

#define TLE493D_W2B6_MOD1_FP_MASK     BIT(7)        /* mode parity */
#define TLE493D_W2B6_MOD1_ADDR_MASK   GENMASK(6, 5) /* address */
#define TLE493D_W2B6_MOD1_ADDR_A3     (BIT(6) | BIT(5))
#define TLE493D_W2B6_MOD1_ADDR_A2     BIT(6)
#define TLE493D_W2B6_MOD1_ADDR_A1     BIT(5)
#define TLE493D_W2B6_MOD1_ADDR_A0     0U
#define TLE493D_W2B6_MOD1_PR_MASK     BIT(4) /* protocol */
#define TLE493D_W2B6_MOD1_PR_2BYTE    0U
#define TLE493D_W2B6_MOD1_PR_1BYTE    BIT(4)
#define TLE493D_W2B6_MOD1_CA_MASK     BIT(3) /* collision avoidance */
#define TLE493D_W2B6_MOD1_CA_DISABLE  BIT(3)
#define TLE493D_W2B6_MOD1_CA_ENABLE   0U
#define TLE493D_W2B6_MOD1_INT_MASK    BIT(2) /* end of conversion interrupt */
#define TLE493D_W2B6_MOD1_INT_ENABLE  0U
#define TLE493D_W2B6_MOD1_INT_DISABLE BIT(2)
#define TLE493D_W2B6_MOD1_MODE_MASK   GENMASK(1, 0) /* mode */
#define TLE493D_W2B6_MOD1_MODE_MCM    BIT(0)

#define TLE493D_W2B6_MOD2_FP_PARITY_MASK GENMASK(7, 5)

#endif /* ZEPHYR_DRIVERS_SENSOR_INFINEON_TLE493D_W2B6_TLE493D_W2B6_REG_H_ */
