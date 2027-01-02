/*
 * SPDX-FileCopyrightText: 2026 Seunghoon Park
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Synopsys DesignWare Mobile Storage Host Controller (DW_apb_mshc) core.
 *
 * Written from the register description and the programming procedures in
 * the Rockchip RK3568 TRM Part 2, chapter "Mobile Storage Host Controller".
 *
 * This file holds everything that does not depend on the SoC: command
 * handling, data transfer through the FIFO or the internal DMA controller,
 * error recovery and the card clock enable and divider registers. A SoC
 * glue driver provides the device instance, the register layout values in
 * struct dw_mmc_config and the card clock source (struct dw_mmc_platform_ops).
 *
 * Scope: SD cards on a 1-bit or 4-bit bus at 3.3 V, default and high speed
 * (up to 50 MHz). There is no 1.8 V signalling, UHS mode, tuning or eMMC
 * support. The controller is polled. Data is moved by the CPU through the
 * FIFO, or by the internal DMA controller of the host controller when
 * CONFIG_SDHC_DW_MMC_IDMAC is enabled and the buffer allows it.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/logging/log.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "dw_mmc.h"

LOG_MODULE_REGISTER(sdhc_dw_mmc, CONFIG_SDHC_LOG_LEVEL);

/* Controller registers (TRM "Register Summary") */
#define MSHC_CTRL    0x000
#define MSHC_PWREN   0x004
#define MSHC_CLKDIV  0x008
#define MSHC_CLKSRC  0x00c
#define MSHC_CLKENA  0x010
#define MSHC_TMOUT   0x014
#define MSHC_CTYPE   0x018
#define MSHC_BLKSIZ  0x01c
#define MSHC_BYTCNT  0x020
#define MSHC_INTMASK 0x024
#define MSHC_CMDARG  0x028
#define MSHC_CMD     0x02c
#define MSHC_RESP0   0x030
#define MSHC_RESP1   0x034
#define MSHC_RESP2   0x038
#define MSHC_RESP3   0x03c
#define MSHC_RINTSTS 0x044
#define MSHC_STATUS  0x048
#define MSHC_FIFOTH  0x04c
#define MSHC_CDETECT 0x050
#define MSHC_UHSREG  0x074
#define MSHC_BMOD    0x080
#define MSHC_PLDMND  0x084
#define MSHC_DBADDR  0x088
#define MSHC_IDSTS   0x08c

/* SDMMC_CTRL */
#define CTRL_CONTROLLER_RESET BIT(0)
#define CTRL_FIFO_RESET       BIT(1)
#define CTRL_DMA_RESET        BIT(2)
#define CTRL_RESET_ALL        (CTRL_CONTROLLER_RESET | CTRL_FIFO_RESET | CTRL_DMA_RESET)
#define CTRL_DMA_ENABLE       BIT(5)
#define CTRL_USE_INTERNAL_DMA BIT(25)

/* SDMMC_BMOD */
#define BMOD_SOFT_RESET  BIT(0)
#define BMOD_FIXED_BURST BIT(1)
#define BMOD_DMA_ENABLE  BIT(7)

/* SDMMC_IDSTS (write 1 to clear) */
#define IDSTS_FBE BIT(2)
#define IDSTS_CES BIT(5)
#define IDSTS_ALL 0x3ffU

/* Internal DMA descriptor, chain mode (TRM "Internal DMA Controller") */
#define DES0_OWN BIT(31)
#define DES0_CH  BIT(4)
#define DES0_FS  BIT(3)
#define DES0_LD  BIT(2)

/* SDMMC_CLKENA */
#define CLKENA_ENABLE    BIT(0)
#define CLKENA_LOW_POWER BIT(16)

/* SDMMC_CTYPE */
#define CTYPE_4BIT BIT(0)
#define CTYPE_8BIT BIT(16)

/* SDMMC_CMD */
#define CMD_INDEX_MASK      GENMASK(5, 0)
#define CMD_RESPONSE_EXPECT BIT(6)
#define CMD_RESPONSE_LONG   BIT(7)
#define CMD_CHECK_RESP_CRC  BIT(8)
#define CMD_DATA_EXPECTED   BIT(9)
#define CMD_WRITE           BIT(10)
#define CMD_SEND_AUTO_STOP  BIT(12)
#define CMD_WAIT_PRVDATA    BIT(13)
#define CMD_STOP_ABORT      BIT(14)
#define CMD_SEND_INIT       BIT(15)
#define CMD_UPDATE_CLOCK    BIT(21)
#define CMD_USE_HOLD_REG    BIT(29)
#define CMD_START           BIT(31)

/* SDMMC_RINTSTS */
#define INT_RE   BIT(1)
#define INT_CD   BIT(2)
#define INT_DTO  BIT(3)
#define INT_TXDR BIT(4)
#define INT_RXDR BIT(5)
#define INT_RCRC BIT(6)
#define INT_DCRC BIT(7)
#define INT_RTO  BIT(8)
#define INT_DRTO BIT(9)
#define INT_HTO  BIT(10)
#define INT_FRUN BIT(11)
#define INT_HLE  BIT(12)
#define INT_SBE  BIT(13)
#define INT_ACD  BIT(14)
#define INT_EBE  BIT(15)
#define INT_ALL  0xffffffffU

#define INT_DATA_ERR (INT_EBE | INT_SBE | INT_HLE | INT_FRUN | INT_DCRC)
#define INT_DATA_TMO (INT_HTO | INT_DRTO)

/* SDMMC_STATUS */
#define STATUS_DATA_BUSY      BIT(9)
#define STATUS_FIFO_COUNT_POS 17
#define STATUS_FIFO_COUNT_MSK GENMASK(29, 17)

/* SDMMC_FIFOTH */
#define FIFOTH_MSIZE_8     (2U << 28)
#define FIFOTH_RX_WMARK(x) (((x) & GENMASK(11, 0)) << 16)
#define FIFOTH_TX_WMARK(x) ((x) & GENMASK(11, 0))

/* SDMMC_CDETECT: 0 means a card is present */
#define CDETECT_NO_CARD BIT(0)

#define DW_RESET_TIMEOUT_MS      100
#define DW_CMD_ACCEPT_TIMEOUT_MS 100
#define DW_BUSY_TIMEOUT_MS       500
#define DW_DEFAULT_CMD_TMO_MS    1000
#define DW_DEFAULT_DATA_TMO_MS   2000
#define DW_PER_BLOCK_TMO_MS      10
#define DW_ABORT_TIMEOUT_MS      1000

static inline mm_reg_t dw_mmc_base(const struct device *dev)
{
	return DEVICE_MMIO_GET(dev);
}

static inline uint32_t dw_rd(const struct device *dev, uint32_t off)
{
	return sys_read32(dw_mmc_base(dev) + off);
}

static inline void dw_wr(const struct device *dev, uint32_t off, uint32_t val)
{
	sys_write32(val, dw_mmc_base(dev) + off);
}

/*
 * Wait until (register & mask) == want. Spins briefly for the common fast
 * case, then sleeps between polls so long waits do not hog the CPU.
 */
static int dw_wait(const struct device *dev, uint32_t off, uint32_t mask, uint32_t want,
		   int timeout_ms)
{
	if (WAIT_FOR((dw_rd(dev, off) & mask) == want, 200, k_busy_wait(1))) {
		return 0;
	}

	return WAIT_FOR((dw_rd(dev, off) & mask) == want,
			(uint32_t)MAX(timeout_ms, 1) * USEC_PER_MSEC, k_msleep(1))
		       ? 0
		       : -ETIMEDOUT;
}

/*
 * A timeout of SDHC_TIMEOUT_FOREVER waits without a software limit. Every
 * such wait watches error bits (the mask of dw_wait_any(), the error bits in
 * dw_wait_busy_clear() and in the transfer loops) and the controller's own
 * response and data timeouts, so a dead card still ends the wait. There is no
 * software limit, and the data phase is bounded in practice by the controller
 * timeout (DRTO/HTO from SDMMC_TMOUT).
 */
static inline int dw_tmo_ms(int timeout_ms, int dflt)
{
	if (timeout_ms == SDHC_TIMEOUT_FOREVER) {
		return SDHC_TIMEOUT_FOREVER;
	}

	return timeout_ms > 0 ? timeout_ms : dflt;
}

static inline int dw_tmo_at_least(int timeout_ms, int min_ms)
{
	return timeout_ms == SDHC_TIMEOUT_FOREVER ? timeout_ms : MAX(timeout_ms, min_ms);
}

/* Tick at which a data transfer of this size times out, INT64_MAX for none. */
static int64_t dw_data_deadline(const struct sdhc_data *data)
{
	int64_t ms;

	if (data->timeout_ms == SDHC_TIMEOUT_FOREVER) {
		return INT64_MAX;
	}
	ms = (int64_t)(data->timeout_ms > 0 ? data->timeout_ms : DW_DEFAULT_DATA_TMO_MS) +
	     (int64_t)DW_PER_BLOCK_TMO_MS * data->blocks;

	return k_uptime_ticks() + k_ms_to_ticks_ceil64(ms);
}

/*
 * Wait until any bit of mask is set; the register value is returned in *val.
 * Spins briefly, then sleeps between polls, like dw_wait().
 */
static int dw_wait_any(const struct device *dev, uint32_t off, uint32_t mask, int timeout_ms,
		       uint32_t *val)
{
	bool done = WAIT_FOR(((*val = dw_rd(dev, off)) & mask) != 0U, 200, k_busy_wait(1));

	if (done) {
		return 0;
	}

	if (timeout_ms == SDHC_TIMEOUT_FOREVER) {
		while (((*val = dw_rd(dev, off)) & mask) == 0U) {
			k_msleep(1);
		}

		return 0;
	}

	return WAIT_FOR(((*val = dw_rd(dev, off)) & mask) != 0U,
			(uint32_t)MAX(timeout_ms, 1) * USEC_PER_MSEC, k_msleep(1))
		       ? 0
		       : -ETIMEDOUT;
}

/* Wait until the card releases the data line (data busy clears). */
static int dw_wait_busy_clear(const struct device *dev, int timeout_ms)
{
	uint32_t st;

	if (timeout_ms != SDHC_TIMEOUT_FOREVER) {
		return dw_wait(dev, MSHC_STATUS, STATUS_DATA_BUSY, 0, timeout_ms);
	}

	while ((dw_rd(dev, MSHC_STATUS) & STATUS_DATA_BUSY) != 0U) {
		st = dw_rd(dev, MSHC_RINTSTS);
		if ((st & (INT_DATA_ERR | INT_DATA_TMO)) != 0U) {
			LOG_ERR("error while the card is busy, RINTSTS 0x%08x", st);
			return (st & INT_DATA_ERR) != 0U ? -EIO : -ETIMEDOUT;
		}
		k_msleep(1);
	}

	return 0;
}

/* Reset bits in SDMMC_CTRL clear themselves when the reset completes. */
static int dw_reset_bits(const struct device *dev, uint32_t bits)
{
	int ret;

	dw_wr(dev, MSHC_CTRL, dw_rd(dev, MSHC_CTRL) | bits);
	ret = dw_wait(dev, MSHC_CTRL, bits, 0, DW_RESET_TIMEOUT_MS);
	if (ret != 0) {
		LOG_ERR("reset 0x%x did not complete, CTRL 0x%08x", bits, dw_rd(dev, MSHC_CTRL));
	}

	return ret;
}

/* The controller has not taken the last command (CMD.start_cmd set). */
static bool dw_cmd_pending(const struct device *dev)
{
	return (dw_rd(dev, MSHC_CMD) & CMD_START) != 0U;
}

/*
 * Write SDMMC_CMD and wait for the controller to take it (start_cmd clears).
 * No command register may be written while start_cmd is set.
 */
static int dw_issue_cmd(const struct device *dev, uint32_t cmd)
{
	if (dw_cmd_pending(dev)) {
		return -EBUSY;
	}

	dw_wr(dev, MSHC_CMD, cmd | CMD_START);

	return dw_wait(dev, MSHC_CMD, CMD_START, 0, DW_CMD_ACCEPT_TIMEOUT_MS);
}

/* Move SDMMC_CLKDIV, SDMMC_CLKSRC and SDMMC_CLKENA into the card clock domain. */
static int dw_update_clock(const struct device *dev)
{
	return dw_issue_cmd(dev, CMD_UPDATE_CLOCK | CMD_WAIT_PRVDATA);
}

static int dw_card_clock_off(const struct device *dev)
{
	struct dw_mmc_data *data = dev->data;

	dw_wr(dev, MSHC_CLKENA, 0);
	data->card_clock_req = 0;

	return dw_update_clock(dev);
}

/*
 * Set the card clock to the highest rate the platform offers that does not
 * exceed freq. The platform selects the clock source, the divider stays at 0.
 */
static int dw_card_clock_set(const struct device *dev, uint32_t freq)
{
	const struct dw_mmc_config *cfg = dev->config;
	struct dw_mmc_data *data = dev->data;
	int ret;

	if (freq == 0) {
		return dw_card_clock_off(dev);
	}

	/* The clock must be off while the source and divider change. */
	ret = dw_card_clock_off(dev);
	if (ret != 0) {
		return ret;
	}

	ret = cfg->ops->set_clock(dev, freq);
	if (ret != 0) {
		return ret;
	}

	if (cfg->ops->set_phase != NULL) {
		ret = cfg->ops->set_phase(dev, freq);
		if (ret != 0) {
			return ret;
		}
	}

	dw_wr(dev, MSHC_CLKDIV, 0);
	dw_wr(dev, MSHC_CLKSRC, 0);
	dw_wr(dev, MSHC_CLKENA, CLKENA_ENABLE | CLKENA_LOW_POWER);

	ret = dw_update_clock(dev);
	if (ret != 0) {
		return ret;
	}

	data->card_clock_req = freq;

	return 0;
}

static void dw_clear_status(const struct device *dev, uint32_t bits)
{
	/* Writing 1 clears a raw status bit; writing 0 leaves it alone. */
	dw_wr(dev, MSHC_RINTSTS, bits);
}

/*
 * Reset the controller, FIFO and DMA. Used by the reset API and as the last
 * resort when a command was not taken, the controller is still busy after
 * CMD12, or an earlier recovery failed. A controller reset leaves the
 * configuration registers (clock, bus width, FIFO thresholds, interrupt mask)
 * as they were, as the TRM describes and as checked on RK3566, so only an
 * update clock command is sent to make the card clock domain take the clock
 * settings again. That command is refused, and an error returned, when the
 * reset did not clear start_cmd.
 */
static int dw_hard_reset(const struct device *dev)
{
	int ret;

	ret = dw_reset_bits(dev, CTRL_RESET_ALL);
	if (ret != 0) {
		return ret;
	}
	dw_clear_status(dev, INT_ALL);

	return dw_issue_cmd(dev, CMD_UPDATE_CLOCK);
}

/*
 * No command register may be written while start_cmd is set: when a command
 * is stuck, reset the controller before anything else is written.
 */
static int dw_release_start_cmd(const struct device *dev)
{
	return dw_cmd_pending(dev) ? dw_hard_reset(dev) : 0;
}

static int dw_controller_init(const struct device *dev)
{
	const struct dw_mmc_config *cfg = dev->config;
	int ret;

	/*
	 * Switch the internal DMA off whatever the Kconfig choice: the boot loader
	 * may have left it running. The TRM gives no order, so stop DMA first
	 * (CTRL bits, then BMOD reset) and only then reset the controller.
	 */
	dw_wr(dev, MSHC_CTRL, dw_rd(dev, MSHC_CTRL) & ~(CTRL_DMA_ENABLE | CTRL_USE_INTERNAL_DMA));
	dw_wr(dev, MSHC_BMOD, BMOD_SOFT_RESET);
	ret = dw_wait(dev, MSHC_BMOD, BMOD_SOFT_RESET, 0, DW_RESET_TIMEOUT_MS);
	if (ret != 0) {
		return ret;
	}
	dw_wr(dev, MSHC_BMOD, 0);
	dw_wr(dev, MSHC_IDSTS, IDSTS_ALL);

	ret = dw_reset_bits(dev, CTRL_RESET_ALL);
	if (ret != 0) {
		return ret;
	}

	dw_clear_status(dev, INT_ALL);
	/* Polled operation: no interrupt sources are enabled. */
	dw_wr(dev, MSHC_INTMASK, 0);
	/* Maximum data and response timeouts; software timers decide. */
	dw_wr(dev, MSHC_TMOUT, 0xffffffffU);
	dw_wr(dev, MSHC_UHSREG, 0);
	/* Watermarks as recommended: rx = depth / 2 - 1, tx = depth / 2. */
	dw_wr(dev, MSHC_FIFOTH,
	      FIFOTH_MSIZE_8 | FIFOTH_RX_WMARK(cfg->fifo_depth / 2 - 1) |
		      FIFOTH_TX_WMARK(cfg->fifo_depth / 2));

	return 0;
}

static int dw_mmc_get_card_present(const struct device *dev)
{
	const struct dw_mmc_config *cfg = dev->config;

	if (cfg->ops->card_detect != NULL) {
		return cfg->ops->card_detect(dev);
	}

	return (dw_rd(dev, MSHC_CDETECT) & CDETECT_NO_CARD) == 0U;
}

static int dw_mmc_card_busy(const struct device *dev)
{
	return (dw_rd(dev, MSHC_STATUS) & STATUS_DATA_BUSY) != 0U;
}

static int dw_mmc_get_host_props(const struct device *dev, struct sdhc_host_props *props)
{
	const struct dw_mmc_config *cfg = dev->config;

	memset(props, 0, sizeof(*props));
	props->f_min = cfg->min_freq;
	props->f_max = cfg->max_freq;
	props->power_delay = cfg->power_delay_ms;
	props->max_current_330 = cfg->max_current_330;
	props->host_caps.vol_330_support = 1;
	props->host_caps.high_spd_support = 1;
	props->bus_4_bit_support = (cfg->bus_width == 4);

	return 0;
}

static int dw_mmc_set_io(const struct device *dev, struct sdhc_io *ios)
{
	const struct dw_mmc_config *cfg = dev->config;
	struct dw_mmc_data *data = dev->data;
	uint32_t ctype;
	int ret = 0;

	if (cfg->ops->set_io == NULL && ios->signal_voltage != 0 &&
	    ios->signal_voltage != SD_VOL_3_3_V) {
		LOG_ERR("only 3.3 V signalling is supported");
		return -ENOTSUP;
	}

	switch ((int)ios->timing) {
	case 0:
	case SDHC_TIMING_LEGACY:
	case SDHC_TIMING_HS:
	case SDHC_TIMING_SDR12:
	case SDHC_TIMING_SDR25:
		break;
	default:
		LOG_ERR("unsupported timing mode %d", ios->timing);
		return -ENOTSUP;
	}

	switch ((int)ios->bus_width) {
	case 0:
	case SDHC_BUS_WIDTH1BIT:
		ctype = 0;
		break;
	case SDHC_BUS_WIDTH4BIT:
		if (cfg->bus_width < 4) {
			LOG_ERR("4-bit bus is not wired");
			return -ENOTSUP;
		}
		ctype = CTYPE_4BIT;
		break;
	default:
		LOG_ERR("unsupported bus width %d", ios->bus_width);
		return -ENOTSUP;
	}

	if (ios->clock != 0 && (ios->clock > cfg->max_freq || ios->clock < cfg->min_freq)) {
		LOG_ERR("clock %u Hz outside %u..%u Hz", ios->clock, cfg->min_freq, cfg->max_freq);
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	if (dw_release_start_cmd(dev) != 0) {
		LOG_ERR("controller stuck, set_io refused");
		ret = -EIO;
		goto out;
	}

	if (cfg->ops->set_io != NULL) {
		ret = cfg->ops->set_io(dev, ios);
		if (ret != 0) {
			goto out;
		}
	}

	if (ios->power_mode == SDHC_POWER_OFF) {
		ret = dw_card_clock_off(dev);
		dw_wr(dev, MSHC_PWREN, 0);
		data->init_clocks_sent = false;
		goto out;
	}

	if (ios->power_mode == SDHC_POWER_ON) {
		dw_wr(dev, MSHC_PWREN, 1);
	}

	if (ios->bus_width != 0) {
		dw_wr(dev, MSHC_CTYPE, ctype);
	}

	if (ios->clock != 0 && ios->clock != data->card_clock_req) {
		ret = dw_card_clock_set(dev, ios->clock);
	} else if (ios->clock == 0 && data->card_clock_req != 0) {
		ret = dw_card_clock_off(dev);
	}

out:
	k_mutex_unlock(&data->lock);

	return ret;
}

/* Build the SDMMC_CMD response flags for an SD response type. */
static uint32_t dw_response_flags(uint32_t rsp_type)
{
	switch (rsp_type & SDHC_NATIVE_RESPONSE_MASK) {
	case SD_RSP_TYPE_NONE:
		return 0;
	case SD_RSP_TYPE_R2:
		return CMD_RESPONSE_EXPECT | CMD_RESPONSE_LONG | CMD_CHECK_RESP_CRC;
	case SD_RSP_TYPE_R3:
	case SD_RSP_TYPE_R4:
		/* These responses carry no valid CRC. */
		return CMD_RESPONSE_EXPECT;
	default:
		return CMD_RESPONSE_EXPECT | CMD_CHECK_RESP_CRC;
	}
}

static bool dw_cmd_timeout_expected(uint32_t opcode)
{
	/*
	 * Card type probing: v1 cards ignore CMD8, memory cards ignore SDIO CMD5/CMD52.
	 * CMD12 is ignored by a card that is already in the transfer state; the
	 * caller judges the outcome from the controller state and reports it.
	 */
	return opcode == SD_STOP_TRANSMISSION || opcode == SD_SEND_IF_COND ||
	       opcode == SD_APP_CMD || opcode == SDIO_SEND_OP_COND || opcode == SDIO_RW_DIRECT;
}

/* Abandon a failed transfer: drop pending status and empty the FIFO. */
static void dw_recover(const struct device *dev, bool had_data)
{
	dw_clear_status(dev, INT_ALL);
	if (had_data && dw_reset_bits(dev, CTRL_FIFO_RESET) != 0) {
		LOG_WRN("FIFO reset failed while abandoning a transfer");
	}
}

static int dw_fifo_count(const struct device *dev)
{
	return FIELD_GET(STATUS_FIFO_COUNT_MSK, dw_rd(dev, MSHC_STATUS));
}

/*
 * Move data with the CPU through the FIFO.
 *
 * The data transfer over (DTO) bit can be set together with RXDR/TXDR, and
 * can precede the last words leaving the FIFO. Remember that DTO was seen
 * and only clear RXDR/TXDR on their own, so DTO is never lost and a transfer
 * is complete only when DTO was seen and all words were moved.
 */
static int dw_pio_xfer(const struct device *dev, struct sdhc_data *data, bool is_write)
{
	const struct dw_mmc_config *cfg = dev->config;
	const uint32_t fifo_offset = cfg->fifo_offset;
	uint8_t *p = data->data;
	size_t bytes_left = (size_t)data->block_size * data->blocks;
	int64_t end = dw_data_deadline(data);
	bool dto_seen = false;

	while (true) {
		uint32_t st = dw_rd(dev, MSHC_RINTSTS);
		size_t n = 0;
		size_t full;

		if ((st & INT_DATA_ERR) != 0U) {
			LOG_ERR("data error, RINTSTS 0x%08x", st);
			return -EIO;
		}
		if ((st & INT_DATA_TMO) != 0U) {
			LOG_ERR("data timeout, RINTSTS 0x%08x", st);
			return -ETIMEDOUT;
		}

		if ((st & INT_DTO) != 0U) {
			dto_seen = true;
		}

		if (is_write) {
			if ((st & INT_TXDR) != 0U) {
				dw_clear_status(dev, INT_TXDR);
				n = MIN(DIV_ROUND_UP(bytes_left, sizeof(uint32_t)),
					cfg->fifo_depth - dw_fifo_count(dev));
				full = MIN(n, bytes_left / sizeof(uint32_t));
				for (size_t i = 0; i < full; i++) {
					dw_wr(dev, fifo_offset, UNALIGNED_GET((uint32_t *)p));
					p += sizeof(uint32_t);
				}
				bytes_left -= full * sizeof(uint32_t);
				if (n > full) {
					uint32_t word = 0;

					/* BYTCNT drops the padding of a last partial word. */
					memcpy(&word, p, bytes_left);
					dw_wr(dev, fifo_offset, word);
					p += bytes_left;
					bytes_left = 0;
				}
			}
		} else if ((st & (INT_RXDR | INT_DTO)) != 0U || dto_seen) {
			if ((st & INT_RXDR) != 0U) {
				dw_clear_status(dev, INT_RXDR);
			}
			n = MIN(DIV_ROUND_UP(bytes_left, sizeof(uint32_t)),
				(size_t)dw_fifo_count(dev));
			full = MIN(n, bytes_left / sizeof(uint32_t));
			for (size_t i = 0; i < full; i++) {
				UNALIGNED_PUT(dw_rd(dev, fifo_offset), (uint32_t *)p);
				p += sizeof(uint32_t);
			}
			bytes_left -= full * sizeof(uint32_t);
			if (n > full) {
				uint32_t word = dw_rd(dev, fifo_offset);

				/* Only the valid bytes of a last partial word are kept. */
				memcpy(p, &word, bytes_left);
				p += bytes_left;
				bytes_left = 0;
			}
		}

		if (dto_seen && bytes_left == 0U) {
			/* An error may have been raised since RINTSTS was read above. */
			st = dw_rd(dev, MSHC_RINTSTS);
			if ((st & INT_DATA_ERR) != 0U) {
				LOG_ERR("data error at the end, RINTSTS 0x%08x", st);
				return -EIO;
			}

			return 0;
		}
		if (dto_seen && n == 0U) {
			/* The card ended the transfer before all words moved. */
			LOG_ERR("transfer ended early, %zu bytes left, "
				"RINTSTS 0x%08x STATUS 0x%08x CTRL 0x%08x BMOD 0x%08x BYTCNT "
				"0x%08x",
				bytes_left, dw_rd(dev, MSHC_RINTSTS), dw_rd(dev, MSHC_STATUS),
				dw_rd(dev, MSHC_CTRL), dw_rd(dev, MSHC_BMOD),
				dw_rd(dev, MSHC_BYTCNT));
			return -EIO;
		}
		if (k_uptime_ticks() >= end) {
			LOG_ERR("data transfer timeout, %zu bytes left, "
				"RINTSTS 0x%08x STATUS 0x%08x CTRL 0x%08x BMOD 0x%08x BYTCNT "
				"0x%08x",
				bytes_left, dw_rd(dev, MSHC_RINTSTS), dw_rd(dev, MSHC_STATUS),
				dw_rd(dev, MSHC_CTRL), dw_rd(dev, MSHC_BMOD),
				dw_rd(dev, MSHC_BYTCNT));
			return -ETIMEDOUT;
		}
	}
}

#ifdef CONFIG_SDHC_DW_MMC_IDMAC
/*
 * Internal DMA controller support.
 *
 * The descriptors form a chain of DW_MMC_IDMAC_DESC_COUNT entries that each
 * cover up to DW_MMC_IDMAC_CHUNK_SIZE bytes. The whole chain is written before
 * the command is issued and is not touched by the CPU until the transfer is
 * over, so the descriptors can share cache lines: the CPU cleans whole lines
 * once before the transfer and afterwards only invalidates the whole line of
 * the last descriptor to see the OWN bit the controller cleared.
 */

/*
 * The descriptors and the DMA engine use physical addresses, the CPU uses
 * the virtual ones. This is only valid for the permanent mapping of RAM,
 * which is what dw_idmac_eligible() checks. The descriptor fields are 32
 * bits wide, so a physical address of 4 GiB or more cannot be used.
 */
static inline uint64_t dw_idmac_phys(const void *virt)
{
	return (uint64_t)K_MEM_PHYS_ADDR((uintptr_t)virt);
}

/* Unit of descriptor cache maintenance, also when the line size is not known. */
static inline size_t dw_idmac_desc_line(void)
{
	return MAX(sys_cache_data_line_size_get(), sizeof(struct dw_mmc_idmac_desc));
}

static bool dw_idmac_eligible(const struct dw_mmc_config *cfg, const struct sdhc_data *data)
{
	size_t bytes = (size_t)data->block_size * data->blocks;
	uintptr_t addr = (uintptr_t)data->data;
	size_t align = MAX(sys_cache_data_line_size_get(), sizeof(uint32_t));

	if (bytes > (size_t)DW_MMC_IDMAC_DESC_COUNT * DW_MMC_IDMAC_CHUNK_SIZE) {
		return false;
	}
	/* Cache maintenance works on whole lines, so the buffer must too. */
	if ((addr % align) != 0U || (bytes % align) != 0U) {
		return false;
	}
	/* Only RAM that is mapped by the kernel can be translated. */
	if (!IS_SRAM_ADDRESS(dw_idmac_phys(data->data)) ||
	    !IS_SRAM_ADDRESS(dw_idmac_phys(data->data) + bytes - 1U)) {
		return false;
	}
	/* The descriptors hold 32-bit physical addresses. */
	if ((dw_idmac_phys(data->data) + bytes) > UINT32_MAX ||
	    (dw_idmac_phys(cfg->desc) +
	     sizeof(struct dw_mmc_idmac_desc) * DW_MMC_IDMAC_DESC_COUNT) > UINT32_MAX) {
		return false;
	}

	return true;
}

static int dw_idmac_start(const struct device *dev, struct sdhc_data *data, bool is_write)
{
	const struct dw_mmc_config *cfg = dev->config;
	size_t bytes = (size_t)data->block_size * data->blocks;
	size_t chunks = DIV_ROUND_UP(bytes, DW_MMC_IDMAC_CHUNK_SIZE);
	uint32_t buf = (uint32_t)dw_idmac_phys(data->data);
	uint32_t desc_phys = (uint32_t)dw_idmac_phys(cfg->desc);
	int ret;

	/* A read must not meet a dirty line that is evicted over the DMA data. */
	if (is_write) {
		(void)sys_cache_data_flush_range(data->data, bytes);
	} else {
		(void)sys_cache_data_flush_and_invd_range(data->data, bytes);
	}

	dw_wr(dev, MSHC_BMOD, BMOD_SOFT_RESET);
	ret = dw_wait(dev, MSHC_BMOD, BMOD_SOFT_RESET, 0, DW_RESET_TIMEOUT_MS);
	if (ret != 0) {
		LOG_ERR("internal DMA soft reset did not complete, BMOD 0x%08x",
			dw_rd(dev, MSHC_BMOD));
		return ret;
	}
	dw_wr(dev, MSHC_IDSTS, IDSTS_ALL);

	for (size_t i = 0; i < chunks; i++) {
		struct dw_mmc_idmac_desc *d = &cfg->desc[i];
		size_t len = MIN(bytes - i * DW_MMC_IDMAC_CHUNK_SIZE,
				 (size_t)DW_MMC_IDMAC_CHUNK_SIZE);

		d->des0 = DES0_OWN | DES0_CH | (i == 0U ? DES0_FS : 0U) |
			  (i == chunks - 1U ? DES0_LD : 0U);
		d->des1 = len;
		d->des2 = buf + i * DW_MMC_IDMAC_CHUNK_SIZE;
		d->des3 = desc_phys + ((i + 1U) % chunks) * sizeof(struct dw_mmc_idmac_desc);
	}
	(void)sys_cache_data_flush_range(
		cfg->desc,
		ROUND_UP(chunks * sizeof(struct dw_mmc_idmac_desc), dw_idmac_desc_line()));
	barrier_dsync_fence_full();

	dw_wr(dev, MSHC_DBADDR, desc_phys);
	dw_wr(dev, MSHC_CTRL, dw_rd(dev, MSHC_CTRL) | CTRL_DMA_ENABLE | CTRL_USE_INTERNAL_DMA);
	dw_wr(dev, MSHC_BMOD, BMOD_DMA_ENABLE | BMOD_FIXED_BURST);

	return 0;
}

static void dw_idmac_stop(const struct device *dev, bool failed)
{
	dw_wr(dev, MSHC_CTRL, dw_rd(dev, MSHC_CTRL) & ~(CTRL_DMA_ENABLE | CTRL_USE_INTERNAL_DMA));
	dw_wr(dev, MSHC_BMOD, 0);
	dw_wr(dev, MSHC_IDSTS, IDSTS_ALL);
	if (failed && dw_reset_bits(dev, CTRL_DMA_RESET | CTRL_FIFO_RESET) != 0) {
		LOG_WRN("DMA and FIFO reset failed after a failed transfer");
	}
}

/*
 * The transfer is over when the card side has finished (DTO) and the DMA
 * controller handed the last descriptor back: on a read it may still be
 * moving the end of the FIFO to memory when DTO is set.
 */
static int dw_idmac_wait(const struct device *dev, struct sdhc_data *data, bool is_write)
{
	const struct dw_mmc_config *cfg = dev->config;
	size_t bytes = (size_t)data->block_size * data->blocks;
	size_t chunks = DIV_ROUND_UP(bytes, DW_MMC_IDMAC_CHUNK_SIZE);
	struct dw_mmc_idmac_desc *last = &cfg->desc[chunks - 1U];
	size_t line = dw_idmac_desc_line();
	uintptr_t last_start = ROUND_DOWN((uintptr_t)last, line);
	size_t last_len = ROUND_UP((uintptr_t)last + sizeof(*last), line) - last_start;
	int64_t end = dw_data_deadline(data);
	bool dto_seen = false;

	while (true) {
		uint32_t st = dw_rd(dev, MSHC_RINTSTS);
		uint32_t ids = dw_rd(dev, MSHC_IDSTS);

		if ((st & INT_DATA_ERR) != 0U || (ids & (IDSTS_FBE | IDSTS_CES)) != 0U) {
			LOG_ERR("data error, RINTSTS 0x%08x IDSTS 0x%08x", st, ids);
			return -EIO;
		}
		if ((st & INT_DATA_TMO) != 0U) {
			LOG_ERR("data timeout, RINTSTS 0x%08x", st);
			return -ETIMEDOUT;
		}
		if ((st & INT_DTO) != 0U) {
			dto_seen = true;
		}

		if (dto_seen) {
			(void)sys_cache_data_invd_range((void *)last_start, last_len);
			if ((last->des0 & DES0_OWN) == 0U) {
				break;
			}
		}
		if (k_uptime_ticks() >= end) {
			LOG_ERR("DMA transfer timeout, RINTSTS 0x%08x IDSTS 0x%08x", st, ids);
			return -ETIMEDOUT;
		}
		k_busy_wait(1);
	}

	if (!is_write) {
		(void)sys_cache_data_invd_range(data->data, bytes);
	}

	return 0;
}
#else
static inline bool dw_idmac_eligible(const struct dw_mmc_config *cfg, const struct sdhc_data *data)
{
	ARG_UNUSED(cfg);
	ARG_UNUSED(data);

	return false;
}

static inline int dw_idmac_start(const struct device *dev, struct sdhc_data *data, bool is_write)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(data);
	ARG_UNUSED(is_write);

	return -ENOTSUP;
}

static inline int dw_idmac_wait(const struct device *dev, struct sdhc_data *data, bool is_write)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(data);
	ARG_UNUSED(is_write);

	return -ENOTSUP;
}

static inline void dw_idmac_stop(const struct device *dev, bool failed)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(failed);
}
#endif /* CONFIG_SDHC_DW_MMC_IDMAC */

/* One attempt of a request, called with the lock held. */
static int dw_mmc_request_once(const struct device *dev, struct sdhc_command *cmd,
			       struct sdhc_data *data);

/*
 * Send CMD12 as a stop/abort command and wait until the card leaves the busy
 * state. The stop/abort bit makes the controller send it even while the data
 * state machine of the failed transfer has not finished, and
 * dw_mmc_request_once() skips its wait for data busy for this opcode.
 */
static int dw_send_stop(const struct device *dev)
{
	struct sdhc_command stop = {
		.opcode = SD_STOP_TRANSMISSION,
		.arg = 0,
		.response_type = SD_RSP_TYPE_R1b,
		.timeout_ms = DW_ABORT_TIMEOUT_MS,
	};
	int ret;

	ret = dw_mmc_request_once(dev, &stop, NULL);
	if (ret != 0) {
		return ret;
	}

	/* dw_mmc_request_once() does not wait for busy after a command without data. */
	ret = dw_wait_busy_clear(dev, DW_ABORT_TIMEOUT_MS);
	if (ret != 0) {
		LOG_ERR("card busy after CMD12");
	}

	return ret;
}

static int dw_mmc_reset(const struct device *dev)
{
	struct dw_mmc_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = dw_hard_reset(dev);
	k_mutex_unlock(&data->lock);

	return ret;
}

/*
 * The controller is not stuck: no data transfer in progress (STATUS.data_busy
 * clear), the last command was taken (CMD.start_cmd clear) and no reset is
 * still running.
 */
static bool dw_ctrl_idle(const struct device *dev)
{
	return (dw_rd(dev, MSHC_STATUS) & STATUS_DATA_BUSY) == 0U && !dw_cmd_pending(dev) &&
	       (dw_rd(dev, MSHC_CTRL) & CTRL_RESET_ALL) == 0U;
}

/*
 * Send CMD12 and judge the result by the controller state, not by the card
 * answer: a card already in the transfer state takes CMD12 as an illegal
 * command and does not answer it (response timeout). When the controller is
 * idle afterwards the card was stopped already. Returns 0 when the card
 * answered, 1 when it did not but the controller is idle, a negative errno
 * when the controller is still stuck.
 */
static int dw_stop_card(const struct device *dev)
{
	int ret = dw_send_stop(dev);

	if (ret != 0) {
		if (!dw_ctrl_idle(dev)) {
			LOG_ERR("CMD12 failed (%d), controller still busy, STATUS 0x%08x", ret,
				dw_rd(dev, MSHC_STATUS));
			return ret;
		}
		LOG_DBG("CMD12 failed (%d), controller idle: card was already stopped", ret);
		return 1;
	}

	return 0;
}

/*
 * Bring the card back to the transfer state after a failed data command.
 * The SD stack never sends CMD12 (see sd_ops.c), so the host has to do it.
 * Called with the lock held, after the DMA was stopped. The controller is
 * reset hard only when CMD12 did not leave it idle, or before CMD12 when the
 * failed command is still pending. Returns 0 when the controller is idle again,
 * a negative errno when it is still stuck.
 */
static int dw_abort_transfer(const struct device *dev, uint32_t opcode)
{
	int ret;

	if (dw_cmd_pending(dev)) {
		/* CMD12 cannot be written now, only a controller reset helps. */
		ret = -EBUSY;
	} else {
		ret = dw_reset_bits(dev, CTRL_FIFO_RESET | CTRL_DMA_RESET);
		dw_clear_status(dev, INT_ALL);
		if (ret == 0) {
			ret = dw_stop_card(dev);
		} else {
			LOG_ERR("reset failed (%d), CMD12 not sent after failed CMD%u", ret,
				opcode);
		}
	}
	/* The abort may have been preceded by a DMA that left status bits behind. */
	dw_wr(dev, MSHC_IDSTS, IDSTS_ALL);
	if (ret >= 0) {
		if (ret == 0) {
			LOG_WRN("CMD%u failed, card stopped with CMD12", opcode);
		} else {
			LOG_WRN("CMD%u failed, card was already stopped", opcode);
		}
		return 0;
	}

	LOG_ERR("resetting the controller after failed CMD%u", opcode);
	ret = dw_hard_reset(dev);
	if (ret == 0) {
		ret = dw_stop_card(dev);
	}
	if (ret < 0) {
		LOG_ERR("controller not recovered after failed CMD%u (%d)", opcode, ret);
		return ret;
	}

	return 0;
}

static int dw_mmc_request_once(const struct device *dev, struct sdhc_command *cmd,
			       struct sdhc_data *data)
{
	struct dw_mmc_data *drv = dev->data;
	uint32_t rsp_type = cmd->response_type & SDHC_NATIVE_RESPONSE_MASK;
	uint32_t flags = (cmd->opcode & CMD_INDEX_MASK) | CMD_USE_HOLD_REG;
	bool is_write = false;
	bool auto_stop = false;
	bool dma_active = false;
	bool use_dma = false;
	/* SDMMC_CMD was written, so the card may have seen the command. */
	bool cmd_sent = false;
	/* The card did not answer the command: it never started a data transfer. */
	bool resp_timeout = false;
	bool send_init = false;
	bool is_stop = cmd->opcode == SD_STOP_TRANSMISSION;
	bool pending;
	uint32_t st;
	int tmo_ms;
	int ret;

	if (data != NULL) {
		/* 64 bits: blocks * block_size must not wrap before it is checked. */
		uint64_t bytes = (uint64_t)data->block_size * data->blocks;

		if (data->data == NULL || bytes == 0U || data->block_size > UINT16_MAX) {
			return -EINVAL;
		}
		/*
		 * The FIFO moves 32-bit words. A single block of any length (SDIO CMD53
		 * byte mode) ends with a padded word; blocks that do not end on a word
		 * boundary are not split across FIFO words here, so refuse them.
		 */
		if (data->blocks > 1U && (data->block_size % sizeof(uint32_t)) != 0U) {
			LOG_ERR("%u blocks of %u bytes: block size must be a multiple of 4",
				data->blocks, data->block_size);
			return -ENOTSUP;
		}
		/* SDMMC_BYTCNT is 32 bits wide. Refuse before any register is written. */
		if (bytes > UINT32_MAX) {
			LOG_ERR("transfer too large for BYTCNT: %u blocks of %u bytes",
				data->blocks, data->block_size);
			return -EINVAL;
		}
		if (cmd->opcode == SDIO_RW_EXTENDED) {
			/* SDIO CMD53 carries the direction in its argument. */
			is_write = (cmd->arg & BIT(SDIO_CMD_ARG_RW_SHIFT)) != 0U;
		} else {
			is_write = cmd->opcode == SD_WRITE_SINGLE_BLOCK ||
				   cmd->opcode == SD_WRITE_MULTIPLE_BLOCK;
		}
		/* The SD stack never sends CMD12; the host ends multiple block transfers. */
		auto_stop = cmd->opcode == SD_READ_MULTIPLE_BLOCK ||
			    cmd->opcode == SD_WRITE_MULTIPLE_BLOCK;
		flags |= CMD_DATA_EXPECTED;
		if (is_write) {
			flags |= CMD_WRITE;
		}
		if (auto_stop) {
			flags |= CMD_SEND_AUTO_STOP;
		}
		use_dma = dw_idmac_eligible(dev->config, data);
	}

	flags |= dw_response_flags(cmd->response_type);
	if (cmd->opcode == SD_STOP_TRANSMISSION) {
		flags |= CMD_STOP_ABORT;
	} else {
		flags |= CMD_WAIT_PRVDATA;
	}

	tmo_ms = dw_tmo_ms(cmd->timeout_ms, DW_DEFAULT_CMD_TMO_MS);

	if (!drv->init_clocks_sent || cmd->opcode == SD_GO_IDLE_STATE) {
		/* 80 clocks must precede the first command after power up. */
		flags |= CMD_SEND_INIT;
		send_init = true;
	}

	/*
	 * A command still pending blocks every register write, CMD12 included.
	 * Check it before anything is written.
	 */
	pending = dw_cmd_pending(dev);
	if (pending || (drv->needs_recovery && !is_stop)) {
		if (!pending && dw_ctrl_idle(dev)) {
			LOG_DBG("controller idle again, recovery flag cleared");
			ret = 0;
		} else {
			/* Report the first refusal only, the rest is repeated noise. */
			if (drv->recovery_reported) {
				LOG_DBG("retrying the recovery that failed earlier");
			} else {
				LOG_WRN("controller stuck before CMD%u, recovering", cmd->opcode);
			}
			ret = dw_hard_reset(dev);
			if (ret == 0 && drv->needs_recovery && !is_stop) {
				ret = dw_stop_card(dev);
			}
		}
		if (ret < 0) {
			if (drv->recovery_reported) {
				LOG_DBG("recovery failed again (%d), CMD%u refused", ret,
					cmd->opcode);
			} else {
				LOG_ERR("recovery failed (%d), CMD%u refused", ret, cmd->opcode);
				drv->recovery_reported = true;
			}
			drv->needs_recovery = true;
			return -EIO;
		}
		/* A CMD12 from the caller leaves the flag to the next other command. */
		if (!is_stop) {
			drv->needs_recovery = false;
			drv->recovery_reported = false;
		}
	}

	/*
	 * A stop/abort command exists to end a transfer that keeps the card busy,
	 * so it must not wait for the data line to become idle.
	 */
	if (!is_stop) {
		ret = dw_wait(dev, MSHC_STATUS, STATUS_DATA_BUSY, 0, DW_BUSY_TIMEOUT_MS);
		if (ret != 0) {
			LOG_ERR("card busy before CMD%u", cmd->opcode);
			return ret;
		}
	}

	dw_clear_status(dev, INT_ALL);

	if (data != NULL) {
		dw_wr(dev, MSHC_BLKSIZ, data->block_size);
		dw_wr(dev, MSHC_BYTCNT, data->block_size * data->blocks);
		ret = dw_reset_bits(dev, CTRL_FIFO_RESET);
		if (ret != 0) {
			LOG_ERR("FIFO reset before CMD%u failed", cmd->opcode);
			return ret;
		}
		if (use_dma) {
			/* The DMA must be armed before the command is written. */
			dma_active = true;
			ret = dw_idmac_start(dev, data, is_write);
			if (ret != 0) {
				goto fail;
			}
		}
	}

	dw_wr(dev, MSHC_CMDARG, cmd->arg);
	cmd_sent = true;
	ret = dw_issue_cmd(dev, flags);
	if (ret != 0) {
		LOG_ERR("CMD%u was not accepted", cmd->opcode);
		goto fail;
	}
	if (send_init) {
		drv->init_clocks_sent = true;
	}

	/* A response timeout ends the command without a response. */
	ret = dw_wait_any(dev, MSHC_RINTSTS, INT_CD | INT_RTO | INT_HLE, tmo_ms, &st);
	if (ret != 0) {
		LOG_ERR("CMD%u done timeout, RINTSTS 0x%08x STATUS 0x%08x", cmd->opcode,
			dw_rd(dev, MSHC_RINTSTS), dw_rd(dev, MSHC_STATUS));
		goto fail;
	}

	if ((st & INT_RTO) != 0U) {
		if (dw_cmd_timeout_expected(cmd->opcode)) {
			LOG_DBG("CMD%u response timeout", cmd->opcode);
		} else {
			LOG_ERR("CMD%u response timeout", cmd->opcode);
		}
		resp_timeout = true;
		ret = -ETIMEDOUT;
		goto fail;
	}
	if ((st & (INT_HLE | INT_RE)) != 0U ||
	    ((flags & CMD_CHECK_RESP_CRC) != 0U && (st & INT_RCRC) != 0U)) {
		LOG_ERR("CMD%u response error, RINTSTS 0x%08x", cmd->opcode, st);
		ret = -EIO;
		goto fail;
	}

	if (auto_stop) {
		/*
		 * Drop the status of this command, so that an error bit that is
		 * set later belongs to the automatic stop command.
		 */
		dw_clear_status(dev, INT_RTO | INT_RCRC | INT_RE);
	}

	if (rsp_type != SD_RSP_TYPE_NONE) {
		cmd->response[0] = dw_rd(dev, MSHC_RESP0);
		if (rsp_type == SD_RSP_TYPE_R2) {
			cmd->response[1] = dw_rd(dev, MSHC_RESP1);
			cmd->response[2] = dw_rd(dev, MSHC_RESP2);
			cmd->response[3] = dw_rd(dev, MSHC_RESP3);
		}
	}

	if (data != NULL) {
		if (use_dma) {
			ret = dw_idmac_wait(dev, data, is_write);
			if (ret == 0) {
				dw_idmac_stop(dev, false);
				dma_active = false;
			}
		} else {
			ret = dw_pio_xfer(dev, data, is_write);
		}
		if (ret != 0) {
			goto fail;
		}

		/*
		 * Clear everything except the auto command done bit and the
		 * response errors of the automatic stop command: they may
		 * already be set and are looked at below.
		 */
		dw_clear_status(dev, INT_ALL & ~(INT_ACD | INT_RTO | INT_RCRC | INT_RE));
		if (auto_stop) {
			/*
			 * The stop command needs a full second at least, whatever
			 * timeout the SD stack gave for the first command.
			 */
			ret = dw_wait_any(dev, MSHC_RINTSTS, INT_ACD | INT_RTO | INT_RCRC | INT_RE,
					  dw_tmo_at_least(tmo_ms, DW_DEFAULT_CMD_TMO_MS), &st);
			if (ret != 0) {
				LOG_ERR("auto stop did not complete");
				goto fail;
			}
			if ((st & (INT_RTO | INT_RCRC | INT_RE)) != 0U) {
				LOG_ERR("auto stop error, RINTSTS 0x%08x", st);
				ret = -EIO;
				goto fail;
			}
			dw_clear_status(dev, INT_ACD);
		}
		data->bytes_xfered = data->block_size * data->blocks;
	}

	/*
	 * Without data, the SD stack waits for the end of busy itself
	 * (sdmmc_wait_ready()), so return as soon as the response is in:
	 * an erase can keep the card busy far longer than any fixed timeout.
	 */
	if (data != NULL && (rsp_type == SD_RSP_TYPE_R1b || rsp_type == SD_RSP_TYPE_R5b)) {
		ret = dw_wait_busy_clear(dev, dw_tmo_at_least(tmo_ms, DW_BUSY_TIMEOUT_MS));
		if (ret != 0) {
			LOG_ERR("card busy after CMD%u", cmd->opcode);
			goto fail;
		}
	}

	dw_clear_status(dev, INT_ALL);

	return 0;

fail:
	if (dma_active) {
		dw_idmac_stop(dev, true);
	}
	dw_recover(dev, data != NULL);
	/*
	 * A failed multiple block command leaves the card sending or receiving
	 * blocks until it gets CMD12, and the controller keeps data busy set, so
	 * every later command is refused: always abort it, except when the command
	 * was never issued, or when the card did not answer it (response timeout)
	 * and never started.
	 * A single block command needs CMD12 only while the data line is still
	 * busy after the cleanup: once its block is done the card is back in the
	 * transfer state, where CMD12 is an illegal command. CMD12 itself is never
	 * aborted. SDIO CMD53 is left out: SDIO ends a transfer with CMD52.
	 * A command still pending needs a controller reset; after a data command the
	 * abort does that and then sends CMD12. For the internal CMD12 the caller
	 * handles it.
	 */
	if (!is_stop) {
		if (cmd_sent && data != NULL && cmd->opcode != SDIO_RW_EXTENDED &&
		    ((auto_stop && !resp_timeout) || dw_mmc_card_busy(dev) ||
		     dw_cmd_pending(dev))) {
			if (dw_abort_transfer(dev, cmd->opcode) != 0) {
				drv->needs_recovery = true;
			}
		} else if (dw_release_start_cmd(dev) != 0) {
			drv->needs_recovery = true;
		}
	}

	return ret;
}

/* Send CMD55 again before a repeated application command. */
static int dw_send_app_cmd(const struct device *dev, uint32_t arg)
{
	struct sdhc_command app = {
		.opcode = SD_APP_CMD,
		.arg = arg,
		.response_type = SD_RSP_TYPE_R1,
	};
	int ret;

	ret = dw_mmc_request_once(dev, &app, NULL);
	if (ret != 0) {
		return ret;
	}

	if ((app.response[0] & SD_R1_APP_CMD) == 0U) {
		LOG_ERR("card did not accept CMD55, response 0x%08x", app.response[0]);
		return -EIO;
	}

	return 0;
}

static int dw_mmc_request(const struct device *dev, struct sdhc_command *cmd,
			   struct sdhc_data *data)
{
	struct dw_mmc_data *drv = dev->data;
	uint32_t attempts = (uint32_t)cmd->retries + 1U;
	bool first_logged = false;
	bool retried = false;
	bool is_acmd;
	int ret;

	k_mutex_lock(&drv->lock, K_FOREVER);

	/* An accepted CMD55 covers this one request only. */
	is_acmd = drv->app_cmd && cmd->opcode != SD_APP_CMD;
	drv->app_cmd = false;

	do {
		if (data != NULL) {
			data->bytes_xfered = 0U;
		}
		/* The card drops the APP_CMD state with every command: send CMD55 again. */
		ret = (is_acmd && retried) ? dw_send_app_cmd(dev, drv->app_cmd_arg) : 0;
		if (ret == 0) {
			ret = dw_mmc_request_once(dev, cmd, data);
		}
		retried = true;
		if ((ret != -EIO && ret != -ETIMEDOUT) || attempts <= 1U) {
			break;
		}
		if (!first_logged) {
			/* Only the first failure: the result is that of the last attempt. */
			LOG_WRN("CMD%u failed (%d), retrying (%u attempts left)", cmd->opcode,
				ret, attempts - 1U);
			first_logged = true;
		}
	} while (--attempts > 0U);

	if (ret == 0 && cmd->opcode == SD_APP_CMD && (cmd->response[0] & SD_R1_APP_CMD) != 0U) {
		drv->app_cmd = true;
		drv->app_cmd_arg = cmd->arg;
	}

	k_mutex_unlock(&drv->lock);

	return ret;
}

int dw_mmc_init(const struct device *dev)
{
	const struct dw_mmc_config *cfg = dev->config;
	struct dw_mmc_data *data = dev->data;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	if (cfg->ops == NULL || cfg->ops->set_clock == NULL) {
		LOG_ERR("no card clock operation");
		return -EINVAL;
	}

	/* The watermarks are derived from the depth and have 12 bits. */
	if (cfg->fifo_depth < 2U || cfg->fifo_depth / 2U > GENMASK(11, 0)) {
		LOG_ERR("invalid FIFO depth %u", cfg->fifo_depth);
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_SDHC_DW_MMC_IDMAC) && cfg->desc == NULL) {
		LOG_ERR("no internal DMA descriptors");
		return -EINVAL;
	}

	if (cfg->ops->init != NULL) {
		ret = cfg->ops->init(dev);
		if (ret != 0) {
			return ret;
		}
	}

	k_mutex_init(&data->lock);

	ret = dw_controller_init(dev);
	if (ret != 0) {
		LOG_ERR("controller reset failed: %d", ret);
		return ret;
	}

	/* Identification clock; set_io() takes over when the SD stack starts. */
	dw_wr(dev, MSHC_PWREN, 1);
	dw_wr(dev, MSHC_CTYPE, 0);

	return dw_card_clock_set(dev, cfg->min_freq);
}

DEVICE_API(sdhc, dw_mmc_api) = {
	.reset = dw_mmc_reset,
	.request = dw_mmc_request,
	.set_io = dw_mmc_set_io,
	.get_card_present = dw_mmc_get_card_present,
	.card_busy = dw_mmc_card_busy,
	.get_host_props = dw_mmc_get_host_props,
};
