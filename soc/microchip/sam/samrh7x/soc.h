/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 CisLunar Industries
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/** @file
 * @brief Register access macros for the Microchip SAMRH7X MCU series.
 */

#ifndef ZEPHYR_SOC_MICROCHIP_SAM_SAMRH7X_SOC_H_
#define ZEPHYR_SOC_MICROCHIP_SAM_SAMRH7X_SOC_H_

#ifndef _ASMLANGUAGE

/* Leave out Microchip's SystemInit(), Zephyr has its own startup code */
#define DISABLE_CMSIS_INIT
#define DONT_USE_PREDEFINED_CORE_HANDLERS
#define DONT_USE_PREDEFINED_PERIPHERALS_HANDLERS

#if defined(CONFIG_SOC_SAMRH707F18B)
/* The HAL only has a revision A header */
#include <samrh707f18a.h>
#else
#error Library does not support the specified device.
#endif

/*
 * The usart_sam driver expects a "Usart" struct and US_* names. The HAL only has the FLEXCOM's
 * FLEX_US_* names for these registers, which have the same layout.
 */
typedef struct {
	volatile uint32_t US_CR;
	volatile uint32_t US_MR;
	volatile uint32_t US_IER;
	volatile uint32_t US_IDR;
	volatile uint32_t US_IMR;
	volatile uint32_t US_CSR;
	volatile uint32_t US_RHR;
	volatile uint32_t US_THR;
	volatile uint32_t US_BRGR;
} Usart;

#define US_CSR_RXRDY   FLEX_US_CSR_RXRDY_Msk
#define US_CSR_TXRDY   FLEX_US_CSR_TXRDY_Msk
#define US_CSR_OVRE    FLEX_US_CSR_OVRE_Msk
#define US_CSR_PARE    FLEX_US_CSR_PARE_Msk
#define US_CSR_FRAME   FLEX_US_CSR_FRAME_Msk
#define US_CSR_TXEMPTY FLEX_US_CSR_TXEMPTY_Msk

#define US_MR_PAR_Msk                   FLEX_US_MR_PAR_Msk
#define US_MR_PAR_EVEN                  FLEX_US_MR_PAR_EVEN
#define US_MR_PAR_ODD                   FLEX_US_MR_PAR_ODD
#define US_MR_PAR_SPACE                 FLEX_US_MR_PAR_SPACE
#define US_MR_PAR_MARK                  FLEX_US_MR_PAR_MARK
#define US_MR_PAR_NO                    FLEX_US_MR_PAR_NO
#define US_MR_NBSTOP_Msk                FLEX_US_MR_NBSTOP_Msk
#define US_MR_NBSTOP_1_5_BIT            FLEX_US_MR_NBSTOP_1_5_BIT
#define US_MR_NBSTOP_2_BIT              FLEX_US_MR_NBSTOP_2_BIT
#define US_MR_NBSTOP_1_BIT              FLEX_US_MR_NBSTOP_1_BIT
#define US_MR_CHRL_Msk                  FLEX_US_MR_CHRL_Msk
#define US_MR_CHRL_5_BIT                FLEX_US_MR_CHRL_5_BIT
#define US_MR_CHRL_6_BIT                FLEX_US_MR_CHRL_6_BIT
#define US_MR_CHRL_7_BIT                FLEX_US_MR_CHRL_7_BIT
#define US_MR_CHRL_8_BIT                FLEX_US_MR_CHRL_8_BIT
#define US_MR_USART_MODE_Msk            FLEX_US_MR_USART_MODE_Msk
#define US_MR_USART_MODE_HW_HANDSHAKING FLEX_US_MR_USART_MODE_HW_HANDSHAKING
#define US_MR_USART_MODE_NORMAL         FLEX_US_MR_USART_MODE_NORMAL
#define US_MR_CHMODE_NORMAL             FLEX_US_MR_CHMODE_NORMAL
#define US_MR_USCLKS_MCK                FLEX_US_MR_USCLKS_MCK

#define US_CR_RSTRX  FLEX_US_CR_RSTRX_Msk
#define US_CR_RSTTX  FLEX_US_CR_RSTTX_Msk
#define US_CR_RXDIS  FLEX_US_CR_RXDIS_Msk
#define US_CR_TXDIS  FLEX_US_CR_TXDIS_Msk
#define US_CR_RSTSTA FLEX_US_CR_RSTSTA_Msk
#define US_CR_RXEN   FLEX_US_CR_RXEN_Msk
#define US_CR_TXEN   FLEX_US_CR_TXEN_Msk

#define US_BRGR_CD(value) FLEX_US_BRGR_CD(value)
#define US_BRGR_FP(value) FLEX_US_BRGR_FP(value)

#define US_IER_RXRDY FLEX_US_IER_RXRDY_Msk
#define US_IDR_RXRDY FLEX_US_IDR_RXRDY_Msk
#define US_IMR_RXRDY FLEX_US_IMR_RXRDY_Msk
#define US_IER_TXRDY FLEX_US_IER_TXRDY_Msk
#define US_IDR_TXRDY FLEX_US_IDR_TXRDY_Msk
#define US_IMR_TXRDY FLEX_US_IMR_TXRDY_Msk
#define US_IER_OVRE  FLEX_US_IER_OVRE_Msk
#define US_IER_FRAME FLEX_US_IER_FRAME_Msk
#define US_IER_PARE  FLEX_US_IER_PARE_Msk
#define US_IDR_OVRE  FLEX_US_IDR_OVRE_Msk
#define US_IDR_FRAME FLEX_US_IDR_FRAME_Msk
#define US_IDR_PARE  FLEX_US_IDR_PARE_Msk

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_SOC_MICROCHIP_SAM_SAMRH7X_SOC_H_ */
