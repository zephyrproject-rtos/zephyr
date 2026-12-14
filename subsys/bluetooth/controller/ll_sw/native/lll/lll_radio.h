/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_CONTROLLER_LL_SW_NATIVE_LLL_LLL_RADIO_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_CONTROLLER_LL_SW_NATIVE_LLL_LLL_RADIO_H_

/* The radio model takes one Tx or Rx at a time, at an absolute time of its
 * 1MHz counter, which is also the ticker counter, so the roles schedule radio
 * operations as a timer triggered radio would and chain the next one from the
 * end callback in the radio ISR. The model has no ramp-up or Tx/Rx chain
 * delay: the times here and in the events are on air times.
 *
 * The model counts the time in 64 bits. The roles use the low 32 bits, as the
 * ticker does, and lll_radio.c converts between the two.
 */

#include "nbr_2g4_radio_if.h"
#include "nbr_cntr_if.h"

/* As struct nbr_op_result, with the times as 32 bit counter values */
struct lll_radio_evt {
	uint8_t status;     /* NBR_STATUS_* */
	uint32_t ts_end;    /* The us after the last us of the operation */
	/* Only for an Rx that received an access address */
	uint32_t ts_start;  /* Time of the first preamble bit */
	uint32_t ts_aa_end; /* The us after the last access address bit */
	double rssi;        /* dBm */
};

/* An operation that is stopped, or that is requested too late to start, ends
 * with NBR_STATUS_ABORTED, so that a role ends its event in one place.
 */
typedef void (*lll_radio_cb_t)(const struct lll_radio_evt *evt, void *param);

void lll_radio_init(void);
void lll_radio_isr(void);

/* The PDU is read when the transmission starts, as a radio with DMA would,
 * so that an AuxPtr offset filled in after the request is still sent.
 */
void lll_radio_tx(const struct nbr_pkt_cfg *cfg, uint32_t at, const void *pdu,
		  lll_radio_cb_t cb, void *param);

/* With a window_us that is not 0, the Rx ends without a PDU unless an access
 * address has been received within window_us from start. buf needs room for
 * the PDU header and cfg->max_len payload octets.
 */
void lll_radio_rx(const struct nbr_pkt_cfg *cfg, uint32_t start, uint32_t window_us,
		  void *buf, lll_radio_cb_t cb, void *param);

/* cb runs from the radio ISR, as the end of the stopped operation would, so
 * that a role ends its event in the same context whether or not it was
 * stopped.
 */
void lll_radio_stop(lll_radio_cb_t cb, void *param);

/* For an event that has already ended, where no callback is wanted */
void lll_radio_abort(void);

static inline uint32_t lll_radio_now(void)
{
	return (uint32_t)nbr_cntr_get();
}

/* Center frequency of a Bluetooth LE channel index, in MHz */
static inline uint16_t lll_radio_freq_get(uint8_t chan)
{
	switch (chan) {
	case 37U:
		return 2402U;
	case 38U:
		return 2426U;
	case 39U:
		return 2480U;
	default:
		return (chan < 11U) ? (2404U + (chan * 2U)) : (2406U + (chan * 2U));
	}
}

/* Legacy PDUs (PHY_LEGACY) are on the 1M PHY. flags (PHY_FLAGS_*) selects the
 * coding of a Tx on the Coded PHY; an Rx on the Coded PHY receives either.
 */
static inline uint8_t lll_radio_phy(uint8_t phy, uint8_t flags)
{
	switch (phy) {
	case PHY_2M:
		return NBR_PHY_2M;
	case PHY_CODED:
		return ((flags & PHY_FLAGS_S8) != 0U) ? NBR_PHY_CODED_S8 : NBR_PHY_CODED_S2;
	default:
		return NBR_PHY_1M;
	}
}

/* Time from the first preamble bit to the end of the access address on air.
 * On the Coded PHY, addr_us_get() also counts the coding indicator and TERM1,
 * as the Nordic radio signals the address only after them.
 */
static inline uint32_t lll_radio_addr_us(uint8_t phy)
{
	/* Preamble and access address at S=8 (Core Spec Vol 6, Part B,
	 * Section 2.2)
	 */
	return (phy == PHY_CODED) ? (80U + 256U) : addr_us_get(phy);
}

/* The response to a PDU may start up to the active clock jitter early or late
 * (Core Spec Vol 6, Part B, Section 4.2.1), and the peer may be up to the
 * range delay away.
 */
static inline uint32_t lll_radio_tifs_rx_start(uint32_t tx_end_us, uint16_t tifs_us)
{
	return tx_end_us + tifs_us - EVENT_CLOCK_JITTER_US;
}

static inline uint32_t lll_radio_tifs_rx_window(uint8_t phy)
{
	return (EVENT_CLOCK_JITTER_US << 1) + RANGE_DELAY_US + lll_radio_addr_us(phy);
}

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_CONTROLLER_LL_SW_NATIVE_LLL_LLL_RADIO_H_ */
