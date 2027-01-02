/*
 * DesignWare Ethernet QoS timestamp and flexible PPS registers
 *
 * Copyright (c) 2021 BayLibre SAS
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_ETHERNET_DWC_MAC_ETH_DWMAC_PTP_REGS_H_
#define ZEPHYR_DRIVERS_ETHERNET_DWC_MAC_ETH_DWMAC_PTP_REGS_H_

#include <zephyr/net/ptp_time.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define MAC_HW_FEATURE2_PPSOUTNUM GENMASK(26, 24)

#define DWMAC_PTP_MACTSCR    0x0b00
#define DWMAC_PTP_MACSSIR    0x0b04
#define DWMAC_PTP_MACSTSR    0x0b08
#define DWMAC_PTP_MACSTNR    0x0b0c
#define DWMAC_PTP_MACSTSUR   0x0b10
#define DWMAC_PTP_MACSTNUR   0x0b14
#define DWMAC_PTP_MACTSAR    0x0b18
#define DWMAC_PTP_MACPPSCR   0x0b70
#define DWMAC_PTP_MACPPSTTSR 0x0b80
#define DWMAC_PTP_MACPPSTTNR 0x0b84
#define DWMAC_PTP_MACPPSIR   0x0b88
#define DWMAC_PTP_MACPPSWR   0x0b8c

#define DWMAC_PTP_PPSCR_PPSCTRL     GENMASK(3, 0)
#define DWMAC_PTP_PPSCR_PPSEN0      BIT(4)
#define DWMAC_PTP_PPSCR_TRGTMODSEL0 GENMASK(6, 5)
#define DWMAC_PTP_PPSCR_MCGREN0     BIT(7)
#define DWMAC_PTP_PPSTTNR_TRGTBUSY0 BIT(31)

/* Each accumulator overflow advances the PHC by one sub-second increment. */
static inline uint32_t dwmac_ptp_nominal_addend(uint32_t subsec_per_sec, uint32_t ss_incr,
						uint32_t reference_hz)
{
	uint64_t ticks_per_sec = subsec_per_sec / ss_incr;

	return (ticks_per_sec << 32) / reference_hz;
}

/* The caller excludes PHC updates; the counter itself can still roll over. */
static inline void dwmac_ptp_read_digital_locked(mm_reg_t base, struct net_ptp_time *tm)
{
	uint32_t second_2;

	tm->second = sys_read32(base + DWMAC_PTP_MACSTSR);
	tm->nanosecond = sys_read32(base + DWMAC_PTP_MACSTNR);
	second_2 = sys_read32(base + DWMAC_PTP_MACSTSR);
	if (tm->second != second_2 && tm->nanosecond < NSEC_PER_SEC / 2) {
		tm->second = second_2;
	}
}

#endif /* ZEPHYR_DRIVERS_ETHERNET_DWC_MAC_ETH_DWMAC_PTP_REGS_H_ */
