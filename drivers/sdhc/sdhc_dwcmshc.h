/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SDHC_SDHC_DWCMSHC_H_
#define ZEPHYR_DRIVERS_SDHC_SDHC_DWCMSHC_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "sdhc_standard_core.h"

/* DWC MSHC eMMC HS400 mode encoding in HOST_CTRL2[2:0]. */
#define DWCMSHC_CTRL_UHS_HS400 0x0007U

/* DWC MSHC ADMA2 descriptors must not cross a 128 MiB address boundary. */
#define DWCMSHC_ADMA2_BOUNDARY (128U * 1024U * 1024U)
#define DWCMSHC_ADMA2_NUM_DESC 128U

#if defined(CONFIG_DCACHE_LINE_SIZE) && (CONFIG_DCACHE_LINE_SIZE > 4)
#define DWCMSHC_ADMA2_DESC_ALIGN CONFIG_DCACHE_LINE_SIZE
#else
#define DWCMSHC_ADMA2_DESC_ALIGN SDHC_STANDARD_ADMA2_ALIGN
#endif

/* Host-level runtime flags. */
#define DWCMSHC_HOST_USE_ADMA2   BIT(0)
#define DWCMSHC_HOST_INIT_CLOCKS BIT(1)

#define DWCMSHC_CMD_INHIBIT_TIMEOUT_US 200000U

/* Platform deviations from the standard SDHCI capabilities. */
#define DWCMSHC_QUIRK_BROKEN_ADMA2 BIT(0)

struct sdhc_dwcmshc_ops {
	int (*init)(const struct device *dev);
	/* Perform platform reset sequencing and the requested SDHCI software reset. */
	int (*reset)(const struct device *dev, uint8_t mask);
	/*
	 * Perform the complete platform-specific clock transition. When this callback
	 * is present, the common layer does not program the SDHCI clock divider or
	 * enable the internal and card clocks.
	 */
	int (*set_clock)(const struct device *dev, uint32_t clock_hz);
	/* Optional post-IO callback invoked after standard host controls are updated. */
	int (*set_ios_post)(const struct device *dev, const struct sdhc_io *ios);
	/* Optional platform-specific card detection override (e.g. GPIO CD). */
	int (*get_card_present)(const struct device *dev);
	/* Optional platform-specific register dump used after request failures. */
	void (*dump_regs)(const struct device *dev, const char *reason);
};

struct sdhc_dwcmshc_host_config {
	struct sdhc_standard_host_common_config standard;
	bool non_removable;
	const struct sdhc_dwcmshc_ops *ops;
	const void *platform_config;
	/* Connect and enable the controller interrupt, which runs sdhc_dwcmshc_isr(). */
	void (*irq_config_func)(const struct device *dev);
};

struct sdhc_dwcmshc_host {
	struct sdhc_standard_host_common_data standard;
	struct sdhc_io ios;
	uint32_t clock_hz;
	uint32_t max_clk;
	uint32_t flags;
	uint32_t quirks;
	uint16_t version;
	uint8_t clk_mul;
	void *platform_data;
	/* Interrupt status bits the ISR acknowledged since the request started. */
	struct k_event irq_event;
	/* Serializes requests, bus changes, resets and tuning, which share irq_event. */
	struct k_mutex lock;
	/* Keep descriptor table on whole cache lines so flushes do not share lines with state. */
	struct sdhc_standard_adma2_desc32 adma_desc[DWCMSHC_ADMA2_NUM_DESC]
		__aligned(DWCMSHC_ADMA2_DESC_ALIGN);
};

/* Zephyr device data and configuration point directly to these common host structures. */
static inline struct sdhc_dwcmshc_host *sdhc_dwcmshc_get_host(const struct device *dev)
{
	return (struct sdhc_dwcmshc_host *)dev->data;
}

static inline const struct sdhc_dwcmshc_host_config *
sdhc_dwcmshc_get_config(const struct device *dev)
{
	return (const struct sdhc_dwcmshc_host_config *)dev->config;
}

/* Internal helpers shared by the common and platform-specific layers. */
uint16_t sdhc_dwcmshc_calc_clk(const struct sdhc_dwcmshc_host *host, uint32_t input_clk,
			       uint32_t clock_hz, uint32_t *divider);
int sdhc_dwcmshc_enable_clk(const struct device *dev, uint16_t clk);
int sdhc_dwcmshc_sw_reset(const struct device *dev, uint8_t mask);
int sdhc_dwcmshc_wait_inhibit_clear(const struct device *dev, uint32_t mask, k_timeout_t timeout);

int sdhc_dwcmshc_init(const struct device *dev);
void sdhc_dwcmshc_isr(const struct device *dev);
int sdhc_dwcmshc_reset(const struct device *dev);
int sdhc_dwcmshc_request(const struct device *dev, struct sdhc_command *cmd,
			 struct sdhc_data *data);
int sdhc_dwcmshc_set_io(const struct device *dev, struct sdhc_io *ios);
int sdhc_dwcmshc_get_card_present(const struct device *dev);
int sdhc_dwcmshc_execute_tuning(const struct device *dev);
int sdhc_dwcmshc_card_busy(const struct device *dev);
int sdhc_dwcmshc_get_host_props(const struct device *dev, struct sdhc_host_props *props);

#endif /* ZEPHYR_DRIVERS_SDHC_SDHC_DWCMSHC_H_ */
