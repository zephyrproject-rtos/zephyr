/*
 * Copyright (c) 2019 Marc Reilly
 * Copyright (c) 2020 Kim Bøndergaard <kim@fam-boendergaard.dk>
 * Copyright 2023, NXP
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_DISPLAY_ST77XX_H_
#define ZEPHYR_DRIVERS_DISPLAY_DISPLAY_ST77XX_H_

#define ST77XX_SLEEP_OUT_DELAY_MS 120

/* ST7735R */
#define ST7735R_CMD_FRMCTR1  0xB1
#define ST7735R_CMD_FRMCTR2  0xB2
#define ST7735R_CMD_FRMCTR3  0xB3
#define ST7735R_CMD_INVCTR   0xB4
#define ST7735R_CMD_PWCTR1   0xC0
#define ST7735R_CMD_PWCTR2   0xC1
#define ST7735R_CMD_PWCTR3   0xC2
#define ST7735R_CMD_PWCTR4   0xC3
#define ST7735R_CMD_PWCTR5   0xC4
#define ST7735R_CMD_VMCTR1   0xC5
#define ST7735R_CMD_GAMCTRP1 0xE0
#define ST7735R_CMD_GAMCTRN1 0xE1

/* ST7789V */
#define ST7789V_CMD_RAMCTRL   0xB0
#define ST7789V_CMD_RGBCTRL   0xB1
#define ST7789V_CMD_PORCTRL   0xB2
#define ST7789V_CMD_GCTRL     0xB7
#define ST7789V_CMD_DGMEN     0xBA
#define ST7789V_CMD_VCOMS     0xBB
#define ST7789V_CMD_LCMCTRL   0xC0
#define ST7789V_CMD_VDVVRHEN  0xC2
#define ST7789V_CMD_VRH       0xC3
#define ST7789V_CMD_VDS       0xC4
#define ST7789V_CMD_FRCTRL2   0xC6
#define ST7789V_CMD_PWCTRL1   0xD0
#define ST7789V_CMD_CMD2EN    0xDF
#define ST7789V_CMD_PVGAMCTRL 0xE0
#define ST7789V_CMD_NVGAMCTRL 0xE1

/* Digital gamma disabled and the frame rate of the normal mode, both the reset values */
#define ST7789V_DGMEN_DISABLED  0x00
#define ST7789V_FRCTRL2_DEFAULT 0x0F
#define ST7789V_VDVVRHEN_ENABLE 0x01

/* ST7796S */
#define ST7796S_CMD_FRMCTR1 0xB1 /* Frame rate control 1 (normal mode) */
#define ST7796S_CMD_FRMCTR2 0xB2 /* Frame rate control 2 (idle mode) */
#define ST7796S_CMD_FRMCTR3 0xB3 /* Frame rate control 3 (partial mode) */
#define ST7796S_CMD_DIC     0xB4 /* Display inversion control */
#define ST7796S_CMD_BPC     0xB5 /* Blanking porch control */
#define ST7796S_CMD_DFC     0xB6 /* Display function control */
#define ST7796S_CMD_PWR1    0xC0 /* Power control 1 */
#define ST7796S_CMD_PWR2    0xC1 /* Power control 2 */
#define ST7796S_CMD_PWR3    0xC2 /* Power control 3 */
#define ST7796S_CMD_VCMPCTL 0xC5 /* VCOM control */
#define ST7796S_CMD_PGC     0xE0 /* Positive gamma control */
#define ST7796S_CMD_NGC     0xE1 /* Negative gamma control */
#define ST7796S_CMD_DOCA    0xE8 /* Display output control adjust */
#define ST7796S_CMD_CSCON   0xF0 /* Command set control */

#define ST7796S_UNLOCK_1 0xC3
#define ST7796S_UNLOCK_2 0x96
#define ST7796S_LOCK_1   0x3C
#define ST7796S_LOCK_2   0x69

#define ST7796S_CONTROL_16BIT 0x5 /* Sets control interface to 16 bit mode */

/* TEON with TMEM clear: vertical blanking only */
#define ST7796S_TE_VBLANK 0x00

#endif /* ZEPHYR_DRIVERS_DISPLAY_DISPLAY_ST77XX_H_ */
