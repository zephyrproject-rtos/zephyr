/*
 * SPDX-FileCopyrightText: 2026 Seunghoon Park
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Interface between the Synopsys DesignWare Mobile Storage Host Controller
 * core (dw_mmc.c) and the SoC glue drivers that instantiate it.
 *
 * A glue driver defines the device with DEVICE_DT_INST_DEFINE(), using
 * dw_mmc_init() as the init function, dw_mmc_api as the API, a struct
 * dw_mmc_data as the data and a configuration structure that starts with
 * a struct dw_mmc_config (SoC specific fields may follow it).
 */

#ifndef ZEPHYR_DRIVERS_SDHC_DW_MMC_H_
#define ZEPHYR_DRIVERS_SDHC_DW_MMC_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Internal DMA: chain of descriptors that each cover one chunk. */
#define DW_MMC_IDMAC_DESC_COUNT 64
#define DW_MMC_IDMAC_CHUNK_SIZE 4096
/* Keep the descriptors out of cache lines shared with other data. */
#ifdef CONFIG_DCACHE
#define DW_MMC_IDMAC_DESC_ALIGN CONFIG_DCACHE_LINE_SIZE
#else
#define DW_MMC_IDMAC_DESC_ALIGN sizeof(struct dw_mmc_idmac_desc)
#endif

/* Internal DMA descriptor with 32-bit addresses, chain mode. */
struct dw_mmc_idmac_desc {
	uint32_t des0; /* control and status */
	uint32_t des1; /* buffer 1 size in bits [12:0] */
	uint32_t des2; /* buffer 1 address */
	uint32_t des3; /* next descriptor address (chain mode) */
};

/* Per instance descriptor array for a glue driver, and the pointer to put in the config. */
#ifdef CONFIG_SDHC_DW_MMC_IDMAC
#define DW_MMC_IDMAC_DEFINE(n)                                                                     \
	static struct dw_mmc_idmac_desc dw_mmc_idmac_desc_##n[DW_MMC_IDMAC_DESC_COUNT]             \
		__aligned(DW_MMC_IDMAC_DESC_ALIGN);
#define DW_MMC_IDMAC_DESC(n) dw_mmc_idmac_desc_##n
#else
#define DW_MMC_IDMAC_DEFINE(n)
#define DW_MMC_IDMAC_DESC(n) NULL
#endif

/**
 * SoC specific operations of a DesignWare MSHC instance.
 */
struct dw_mmc_platform_ops {
	/**
	 * Optional. Called once from dw_mmc_init() after the registers are mapped and
	 * before the controller is touched (clock and reset controller setup, checks).
	 */
	int (*init)(const struct device *dev);

	/**
	 * Required. Select and set the card clock source for the highest rate that
	 * does not exceed @p freq (Hz, not 0). Called with the card clock disabled; the
	 * core programs the divider and the clock enable afterwards. Returns -EINVAL,
	 * before changing anything, when no source rate is at or below @p freq and
	 * within the minimum and maximum of the instance.
	 */
	int (*set_clock)(const struct device *dev, uint32_t freq);

	/**
	 * Optional. Set the sample and drive phase for the card clock rate @p freq. Called
	 * after set_clock() with the card clock still disabled. When NULL the phase left
	 * by the boot loader stays in use.
	 */
	int (*set_phase)(const struct device *dev, uint32_t freq);

	/**
	 * Optional. Apply the parts of @p ios that the integration handles outside the
	 * core registers, such as the signal voltage switch or pad settings. Called from
	 * the set_io() API with the instance locked, before the core changes the power,
	 * bus width and card clock; an error is returned to the caller and the core
	 * changes nothing. When NULL only 3.3 V signalling is accepted.
	 */
	int (*set_io)(const struct device *dev, struct sdhc_io *ios);

	/**
	 * Optional. Return 1 when a card is present, 0 when not, or a negative errno.
	 * For integrations that detect the card with a GPIO or another block. When NULL
	 * the card detect input of the controller (SDMMC_CDETECT) is read.
	 */
	int (*card_detect)(const struct device *dev);
};

/**
 * Configuration of a DesignWare MSHC instance. Must be the first member of the
 * device configuration, and DEVICE_MMIO_ROM must stay its first member.
 */
struct dw_mmc_config {
	DEVICE_MMIO_ROM;
	const struct dw_mmc_platform_ops *ops;
	/*
	 * Descriptor array of DW_MMC_IDMAC_DESC_COUNT entries, NULL without
	 * CONFIG_SDHC_DW_MMC_IDMAC.
	 */
	struct dw_mmc_idmac_desc *desc;
	uint32_t fifo_depth;
	uint32_t min_freq;
	uint32_t max_freq;
	uint32_t power_delay_ms;
	uint32_t max_current_330;
	/* Offset of the data FIFO register from the controller base. */
	uint32_t fifo_offset;
	uint8_t bus_width;
};

/** Run time data of a DesignWare MSHC instance. DEVICE_MMIO_RAM must stay the first member. */
struct dw_mmc_data {
	DEVICE_MMIO_RAM;
	struct k_mutex lock;
	/* Clock requested by the last set_io(), not the rate that was picked. */
	uint32_t card_clock_req;
	bool init_clocks_sent;
	/* A failed data command could not be recovered: reset before the next command. */
	bool needs_recovery;
	/* The refusal after needs_recovery was logged: later ones are debug only. */
	bool recovery_reported;
	/* The last request was a CMD55 the card accepted; used by the next one. */
	bool app_cmd;
	/* Argument (RCA) of that CMD55. */
	uint32_t app_cmd_arg;
};

extern const struct sdhc_driver_api dw_mmc_api;

/** Init function of the device, to be used by the glue driver. */
int dw_mmc_init(const struct device *dev);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_SDHC_DW_MMC_H_ */
