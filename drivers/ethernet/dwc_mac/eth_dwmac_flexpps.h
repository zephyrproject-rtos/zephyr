/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_ETHERNET_DWC_MAC_ETH_DWMAC_FLEXPPS_H_
#define ZEPHYR_DRIVERS_ETHERNET_DWC_MAC_ETH_DWMAC_FLEXPPS_H_

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/precision_timing/precision_clock_output.h>
#include <zephyr/sys/sys_io.h>

#include "eth_dwmac_flexpps_timing.h"

struct dwmac_flexpps_config {
	mm_reg_t base;
	struct k_spinlock *phc_lock; /* NULL if PHC updates use IRQ exclusion */
	uint32_t feature2;
	uint32_t reference_hz;
	uint32_t resolution_ns;
	uint32_t min_rate_pct;
	uint32_t max_rate_pct;
	bool has_mcgren;
};

enum dwmac_flexpps_state {
	DWMAC_FLEXPPS_IDLE,
	DWMAC_FLEXPPS_RUNNING,
	DWMAC_FLEXPPS_STOPPING,
	DWMAC_FLEXPPS_FAULTED,
};

/* Must be at the start of the PTP clock's device data. */
struct dwmac_flexpps {
	mm_reg_t base;
	struct k_spinlock *phc_lock;
	bool has_mcgren;
	uint32_t output_channel_count;
	struct precision_clock_output_channel_caps output_caps;

	/* Start/stop take the lifecycle lock first. Status and rearm take only output_lock. */
	struct k_mutex output_lifecycle_lock;
	struct k_mutex output_lock;
	enum dwmac_flexpps_state output_state;
	int output_fault_error;
	struct precision_clock_output_waveform_config output_config;
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	struct k_work_q output_rearm_queue;
	struct k_work_delayable output_rearm_work;
	struct k_work_sync output_rearm_sync;

	K_KERNEL_STACK_MEMBER(output_rearm_stack, CONFIG_ETH_DWMAC_FLEXPPS_REARM_STACK_SIZE);

	const struct device *dev;
	uint32_t output_min_rate_pct;
	uint32_t output_max_rate_pct;
	uint32_t output_width;
	struct dwmac_flexpps_rearm_timing output_rearm_timing;
#endif
};

extern const struct precision_clock_output_provider dwmac_flexpps_provider;

/* Stage limits without touching hardware. Call init once after setting up the PHC on success. */
bool dwmac_flexpps_prepare(const struct device *dev, const struct dwmac_flexpps_config *cfg);
void dwmac_flexpps_init(const struct device *dev);

#endif /* ZEPHYR_DRIVERS_ETHERNET_DWC_MAC_ETH_DWMAC_FLEXPPS_H_ */
