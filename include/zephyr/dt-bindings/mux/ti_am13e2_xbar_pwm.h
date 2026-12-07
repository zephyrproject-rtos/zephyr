/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_MUX_TI_AM13E2_XBAR_PWM_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_MUX_TI_AM13E2_XBAR_PWM_H_

/*
 * Packed mux-control cell for the AM13E2 PWM X-BAR: encodes which
 * TRIPx / TZn (0-7 → TRIP1/TZ1 … TRIP8/TZ8), which GxSEL group (0/1),
 * and which one-hot bit (0-31) within that group's 32-bit source-select
 * field a set/get_state/disconnect call addresses. One packed cell lets
 * a single pwm-xbar device instance cover all 8 trips.
 *
 * Source bit positions match SDK DL_XBAR_PWM_* (group = val >> 8,
 * bit = val & 0xff).
 */

#define AM13E2_XBAR_PWM_BIT_SHIFT 0
#define AM13E2_XBAR_PWM_BIT_MASK  0x1F

#define AM13E2_XBAR_PWM_GROUP_SHIFT 5
#define AM13E2_XBAR_PWM_GROUP_MASK  0x1

#define AM13E2_XBAR_PWM_TRIP_SHIFT 6
#define AM13E2_XBAR_PWM_TRIP_MASK  0x7

#define AM13E2_XBAR_PWM_GROUP_G0 0
#define AM13E2_XBAR_PWM_GROUP_G1 1

#define AM13E2_XBAR_PWM_CTRL(trip, group, bit)                                                     \
	((((trip) & AM13E2_XBAR_PWM_TRIP_MASK) << AM13E2_XBAR_PWM_TRIP_SHIFT) |                   \
	 (((group) & AM13E2_XBAR_PWM_GROUP_MASK) << AM13E2_XBAR_PWM_GROUP_SHIFT) |               \
	 (((bit) & AM13E2_XBAR_PWM_BIT_MASK) << AM13E2_XBAR_PWM_BIT_SHIFT))

#define AM13E2_XBAR_PWM_CTRL_TRIP(ctrl)                                                            \
	(((ctrl) >> AM13E2_XBAR_PWM_TRIP_SHIFT) & AM13E2_XBAR_PWM_TRIP_MASK)

#define AM13E2_XBAR_PWM_CTRL_GROUP(ctrl)                                                           \
	(((ctrl) >> AM13E2_XBAR_PWM_GROUP_SHIFT) & AM13E2_XBAR_PWM_GROUP_MASK)

#define AM13E2_XBAR_PWM_CTRL_BIT(ctrl)                                                             \
	(((ctrl) >> AM13E2_XBAR_PWM_BIT_SHIFT) & AM13E2_XBAR_PWM_BIT_MASK)

/* Convenience: named sources on a chosen trip (0-7). */
#define AM13E2_XBAR_PWM_CMPSS0_CTRIPH(trip)                                                        \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 0)
#define AM13E2_XBAR_PWM_CMPSS0_CTRIPL(trip)                                                        \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 1)
#define AM13E2_XBAR_PWM_CMPSS1_CTRIPH(trip)                                                        \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 2)
#define AM13E2_XBAR_PWM_CMPSS1_CTRIPL(trip)                                                        \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 3)
#define AM13E2_XBAR_PWM_CMPSS2_CTRIPH(trip)                                                        \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 4)
#define AM13E2_XBAR_PWM_CMPSS2_CTRIPL(trip)                                                        \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 5)
#define AM13E2_XBAR_PWM_CMPSS3_CTRIPH(trip)                                                        \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 6)
#define AM13E2_XBAR_PWM_CMPSS3_CTRIPL(trip)                                                        \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 7)
#define AM13E2_XBAR_PWM_ADC0_EVT1(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 8)
#define AM13E2_XBAR_PWM_ADC0_EVT2(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 9)
#define AM13E2_XBAR_PWM_ADC0_EVT3(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 10)
#define AM13E2_XBAR_PWM_ADC0_EVT4(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 11)
#define AM13E2_XBAR_PWM_ADC1_EVT1(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 12)
#define AM13E2_XBAR_PWM_ADC1_EVT2(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 13)
#define AM13E2_XBAR_PWM_ADC1_EVT3(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 14)
#define AM13E2_XBAR_PWM_ADC1_EVT4(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 15)
#define AM13E2_XBAR_PWM_ADC2_EVT1(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 16)
#define AM13E2_XBAR_PWM_ADC2_EVT2(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 17)
#define AM13E2_XBAR_PWM_ADC2_EVT3(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 18)
#define AM13E2_XBAR_PWM_ADC2_EVT4(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 19)
#define AM13E2_XBAR_PWM_INPUTXBAR1(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 20)
#define AM13E2_XBAR_PWM_INPUTXBAR2(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 21)
#define AM13E2_XBAR_PWM_INPUTXBAR3(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 22)
#define AM13E2_XBAR_PWM_INPUTXBAR4(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 23)
#define AM13E2_XBAR_PWM_INPUTXBAR5(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 24)
#define AM13E2_XBAR_PWM_INPUTXBAR6(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 25)
#define AM13E2_XBAR_PWM_INPUTXBAR7(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 26)
#define AM13E2_XBAR_PWM_INPUTXBAR8(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 27)
#define AM13E2_XBAR_PWM_INPUTXBAR9(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 28)
#define AM13E2_XBAR_PWM_INPUTXBAR10(trip)                                                          \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 29)
#define AM13E2_XBAR_PWM_INPUTXBAR11(trip)                                                          \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 30)
#define AM13E2_XBAR_PWM_INPUTXBAR12(trip)                                                          \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G0, 31)
#define AM13E2_XBAR_PWM_INPUTXBAR13(trip)                                                          \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 0)
#define AM13E2_XBAR_PWM_INPUTXBAR14(trip)                                                          \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 1)
#define AM13E2_XBAR_PWM_INPUTXBAR15(trip)                                                          \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 2)
#define AM13E2_XBAR_PWM_INPUTXBAR16(trip)                                                          \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 3)
#define AM13E2_XBAR_PWM_ECAP0_OUT(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 4)
#define AM13E2_XBAR_PWM_ECAP1_OUT(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 5)
#define AM13E2_XBAR_PWM_ADCSOCA(trip)                                                              \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 6)
#define AM13E2_XBAR_PWM_ADCSOCB(trip)                                                              \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 7)
#define AM13E2_XBAR_PWM_EXTSYNCOUT(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 8)
#define AM13E2_XBAR_PWM_MCAN_INT0(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 9)
#define AM13E2_XBAR_PWM_EQEP0_ERR(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 12)
#define AM13E2_XBAR_PWM_EQEP1_ERR(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 13)
#define AM13E2_XBAR_PWM_EQEP2_ERR(trip)                                                            \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 14)
#define AM13E2_XBAR_PWM_CPU_HALTED(trip)                                                           \
	AM13E2_XBAR_PWM_CTRL((trip), AM13E2_XBAR_PWM_GROUP_G1, 15)

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_MUX_TI_AM13E2_XBAR_PWM_H_ */
