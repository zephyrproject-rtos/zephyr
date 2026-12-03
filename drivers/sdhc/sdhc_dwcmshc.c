/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Generic SD Host Controller Interface core used by DWC MSHC, based on
 * the SDHCI flow used by U-Boot drivers/mmc/sdhci.c.
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/byteorder.h>

#include "sdhc_dwcmshc.h"

LOG_MODULE_REGISTER(sdhc_dwcmshc, CONFIG_SDHC_LOG_LEVEL);

#define SDHCI_RESET_TIMEOUT_US       100000U
#define SDHCI_CLOCK_TIMEOUT_MS       20U
#define SDHCI_CMD_INHIBIT_TIMEOUT_US 200000U
#define SDHCI_XFER_TIMEOUT_US        10000000U
#define SDHCI_READ_STATUS_TIMEOUT_US 1000000U
#define SDHCI_STOP_TIMEOUT_MS        1000
#define SDHCI_POLL_SPIN_US           100U
#define SDHCI_TUNING_MAX_LOOPS       40U
#define SDHCI_TUNING_TIMEOUT_MS      100
#define SDHCI_DATA_TIMEOUT_MAX       0x0eU

static k_timeout_t sdhc_dwcmshc_request_timeout(int32_t timeout_ms, uint32_t fallback_us)
{
	return (timeout_ms > 0) ? K_MSEC(timeout_ms) : K_USEC(fallback_us);
}

/*
 * Wait before reading a register again when no interrupt reports the change: spin at
 * first, so what completes in microseconds is seen at once, then sleep a tick at a
 * time, so a long wait does not hold the CPU.
 */
static void sdhc_dwcmshc_poll_delay(k_timepoint_t spin_until)
{
	if (sys_timepoint_expired(spin_until)) {
		k_sleep(K_TICKS(1));
	} else {
		k_busy_wait(1U);
	}
}

int sdhc_dwcmshc_wait_inhibit_clear(mm_reg_t base, uint32_t mask, k_timeout_t timeout)
{
	k_timepoint_t deadline = sys_timepoint_calc(timeout);
	k_timepoint_t spin_until = sys_timepoint_calc(K_USEC(SDHCI_POLL_SPIN_US));

	while ((sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE) & mask) != 0U) {
		if (sys_timepoint_expired(deadline)) {
			return -ETIMEDOUT;
		}
		sdhc_dwcmshc_poll_delay(spin_until);
	}

	return 0;
}

/*
 * Wait for any event in mask, or an error, as sdhc_dwcmshc_isr() reports them, and
 * return in status every event seen since the request started.
 */
static int sdhc_dwcmshc_wait_event(struct sdhc_dwcmshc_host *host, uint32_t mask,
				   k_timeout_t timeout, uint32_t *status)
{
	uint32_t matched = k_event_wait(&host->irq_event, mask | SDHCI_INT_ERROR, false, timeout);

	*status = k_event_test(&host->irq_event, SDHCI_INT_ALL_MASK);
	if ((*status & SDHCI_INT_ERROR) != 0U) {
		return ((*status & SDHCI_INT_TIMEOUT) != 0U) ? -ETIMEDOUT : -EIO;
	}

	return (matched != 0U) ? 0 : -ETIMEDOUT;
}

static bool sdhc_dwcmshc_is_tuning_cmd(uint32_t opcode)
{
	return (opcode == SD_SEND_TUNING_BLOCK) || (opcode == MMC_SEND_TUNING_BLOCK);
}

static bool sdhc_dwcmshc_is_read_cmd(const struct sdhc_command *cmd)
{
	if (cmd->opcode == SDIO_RW_EXTENDED) {
		return (cmd->arg & BIT(SDIO_CMD_ARG_RW_SHIFT)) == 0U;
	}

	return (cmd->opcode == SD_READ_SINGLE_BLOCK) || (cmd->opcode == SD_READ_MULTIPLE_BLOCK) ||
	       (cmd->opcode == MMC_SEND_EXT_CSD) || (cmd->opcode == SD_SWITCH) ||
	       (cmd->opcode == SD_APP_SEND_STATUS) ||
	       (cmd->opcode == SD_APP_SEND_NUM_WRITTEN_BLK) || (cmd->opcode == SD_APP_SEND_SCR) ||
	       (cmd->opcode == SD_SEND_TUNING_BLOCK) || (cmd->opcode == MMC_SEND_TUNING_BLOCK);
}

/* CMD18 and CMD25 run until a stop command. */
static bool sdhc_dwcmshc_is_open_ended(const struct sdhc_command *cmd)
{
	return (cmd->opcode == SD_READ_MULTIPLE_BLOCK) || (cmd->opcode == SD_WRITE_MULTIPLE_BLOCK);
}

/*
 * A command without data that gets no response is how a card turns down a probe for
 * another card type (CMD5, CMD8 or CMD55), which the stack can retry many times.
 */
static bool sdhc_dwcmshc_is_probe_timeout(const struct sdhc_data *data, bool is_tuning,
					  uint32_t status)
{
	return (data == NULL) && !is_tuning && ((status & SDHCI_INT_CMD_TIMEOUT) != 0U);
}

static const char *sdhc_dwcmshc_response_name(uint32_t response_type)
{
	switch (response_type & SDHC_NATIVE_RESPONSE_MASK) {
	case SD_RSP_TYPE_NONE:
		return "none";
	case SD_RSP_TYPE_R1:
		return "R1";
	case SD_RSP_TYPE_R1b:
		return "R1b";
	case SD_RSP_TYPE_R2:
		return "R2";
	case SD_RSP_TYPE_R3:
		return "R3";
	case SD_RSP_TYPE_R4:
		return "R4";
	case SD_RSP_TYPE_R5:
		return "R5";
	case SD_RSP_TYPE_R5b:
		return "R5b";
	case SD_RSP_TYPE_R6:
		return "R6";
	case SD_RSP_TYPE_R7:
		return "R7";
	default:
		return "unknown";
	}
}

static __maybe_unused const char *sdhc_dwcmshc_timing_name(enum sdhc_timing_mode timing)
{
	switch (timing) {
	case SDHC_TIMING_LEGACY:
		return "legacy";
	case SDHC_TIMING_HS:
		return "HS";
	case SDHC_TIMING_SDR12:
		return "SDR12";
	case SDHC_TIMING_SDR25:
		return "SDR25";
	case SDHC_TIMING_SDR50:
		return "SDR50";
	case SDHC_TIMING_SDR104:
		return "SDR104";
	case SDHC_TIMING_DDR50:
		return "DDR50";
	case SDHC_TIMING_DDR52:
		return "DDR52";
	case SDHC_TIMING_HS200:
		return "HS200";
	case SDHC_TIMING_HS400:
		return "HS400";
	default:
		return "unknown";
	}
}

static __maybe_unused uint32_t sdhc_dwcmshc_voltage_mv(enum sd_voltage voltage)
{
	switch (voltage) {
	case SD_VOL_1_2_V:
		return 1200U;
	case SD_VOL_1_8_V:
		return 1800U;
	case SD_VOL_3_0_V:
		return 3000U;
	case SD_VOL_3_3_V:
		return 3300U;
	default:
		return 0U;
	}
}

static __maybe_unused const char *sdhc_dwcmshc_power_name(enum sdhc_power power)
{
	switch (power) {
	case SDHC_POWER_OFF:
		return "off";
	case SDHC_POWER_ON:
		return "on";
	default:
		return "unknown";
	}
}

int sdhc_dwcmshc_sw_reset(const struct device *dev, uint8_t mask)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t timeout = SDHCI_RESET_TIMEOUT_US;

	sdhc_dwcmshc_write8(base, mask, SDHCI_SOFTWARE_RESET);
	while ((sdhc_dwcmshc_read8(base, SDHCI_SOFTWARE_RESET) & mask) != 0U) {
		if (timeout == 0U) {
			LOG_ERR("reset 0x%x timed out", mask);
			return -ETIMEDOUT;
		}
		timeout--;
		k_busy_wait(1U);
	}

	return 0;
}

static int sdhc_dwcmshc_reset_mask(const struct device *dev, uint8_t mask)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);

	if ((config->ops != NULL) && (config->ops->reset != NULL)) {
		return config->ops->reset(dev, mask);
	}

	return sdhc_dwcmshc_sw_reset(dev, mask);
}

/* Signal command, data and error events to sdhc_dwcmshc_isr(); card/retune events stay off. */
static void sdhc_dwcmshc_enable_interrupts(mm_reg_t base)
{
	uint32_t mask = SDHCI_INT_DATA_MASK | SDHCI_INT_CMD_MASK;

	sdhc_dwcmshc_write32(base, mask, SDHCI_INT_ENABLE);
	sdhc_dwcmshc_write32(base, mask, SDHCI_SIGNAL_ENABLE);
	sdhc_dwcmshc_write32(base, SDHCI_INT_ALL_MASK, SDHCI_INT_STATUS);
}

static int sdhc_dwcmshc_reset_all_locked(const struct device *dev)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	int ret;

	ret = sdhc_dwcmshc_reset_mask(dev, SDHCI_RESET_ALL);
	if (ret != 0) {
		return ret;
	}

	sdhc_dwcmshc_enable_interrupts(base);
	host->clock = 0U;

	return 0;
}

void sdhc_dwcmshc_isr(const struct device *dev)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t status = sdhc_dwcmshc_read32(base, SDHCI_INT_STATUS);

	if (status != 0U) {
		/* Acknowledge first: the level-sensitive line has to drop before returning. */
		sdhc_dwcmshc_write32(base, status, SDHCI_INT_STATUS);
		k_event_post(&sdhc_dwcmshc_get_host(dev)->irq_event, status);
	}
}

int sdhc_dwcmshc_enable_clk(mm_reg_t base, uint16_t clk)
{
	uint32_t timeout = SDHCI_CLOCK_TIMEOUT_MS * 100U;

	clk |= SDHCI_CLOCK_INT_EN;
	sdhc_dwcmshc_write16(base, clk, SDHCI_CLOCK_CONTROL);

	/* The internal clock settles in microseconds; check it every 10 us. */
	while ((sdhc_dwcmshc_read16(base, SDHCI_CLOCK_CONTROL) & SDHCI_CLOCK_INT_STABLE) == 0U) {
		if (timeout == 0U) {
			LOG_ERR("internal clock never stabilised");
			return -ETIMEDOUT;
		}
		timeout--;
		k_busy_wait(10U);
	}

	clk = sdhc_dwcmshc_read16(base, SDHCI_CLOCK_CONTROL) | SDHCI_CLOCK_CARD_EN;
	sdhc_dwcmshc_write16(base, clk, SDHCI_CLOCK_CONTROL);
	return 0;
}

uint16_t sdhc_dwcmshc_calc_clk(const struct sdhc_dwcmshc_host *host, uint32_t input_clk,
			       uint32_t clock, uint32_t *divider)
{
	uint32_t clk_div;
	uint16_t clk = 0U;

	if (SDHCI_GET_VERSION(host->version) >= SDHCI_SPEC_300) {
		if (host->clk_mul != 0U) {
			for (clk_div = 1U; clk_div < SDHCI_MAX_DIV_PROG_CLK; clk_div++) {
				if ((input_clk / clk_div) <= clock) {
					break;
				}
			}
			clk = SDHCI_PROG_CLOCK_MODE;
			clk_div--;
		} else if (input_clk <= clock) {
			clk_div = 0U;
		} else {
			for (clk_div = 2U; clk_div < SDHCI_MAX_DIV_SPEC_300; clk_div += 2U) {
				if ((input_clk / clk_div) <= clock) {
					break;
				}
			}
			clk_div >>= 1U;
		}
	} else {
		for (clk_div = 1U; clk_div < SDHCI_MAX_DIV_SPEC_200; clk_div <<= 1U) {
			if ((input_clk / clk_div) <= clock) {
				break;
			}
		}
		clk_div >>= 1U;
	}

	clk |= (uint16_t)((clk_div & SDHCI_DIV_MASK) << SDHCI_DIVIDER_SHIFT);
	clk |= (uint16_t)(((clk_div & SDHCI_DIV_HI_MASK) >> SDHCI_DIV_MASK_LEN)
			  << SDHCI_DIVIDER_HI_SHIFT);
	if (divider != NULL) {
		*divider = clk_div;
	}

	return clk;
}

static int sdhc_dwcmshc_set_clock_default(const struct device *dev, uint32_t clock)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint32_t input_clk = host->max_clk;
	uint32_t clk_div;
	uint16_t clk;
	int ret;

	if (sdhc_dwcmshc_wait_inhibit_clear(base, SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT,
					    K_USEC(SDHCI_CMD_INHIBIT_TIMEOUT_US)) != 0) {
		LOG_ERR("clock change to %u blocked, present=0x%08x", clock,
			sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE));
		return -EBUSY;
	}

	sdhc_dwcmshc_write16(base, 0U, SDHCI_CLOCK_CONTROL);
	if (clock == 0U) {
		LOG_DBG("clock disabled");
		return 0;
	}

	clk = sdhc_dwcmshc_calc_clk(host, input_clk, clock, &clk_div);

	ret = sdhc_dwcmshc_enable_clk(base, clk);
	if (ret == 0) {
		LOG_DBG("clock request=%u input=%u div=%u ctrl=0x%04x", clock, input_clk, clk_div,
			sdhc_dwcmshc_read16(base, SDHCI_CLOCK_CONTROL));
	}

	return ret;
}

static int sdhc_dwcmshc_set_clock(const struct device *dev, uint32_t clock)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	int ret;

	if ((config->ops != NULL) && (config->ops->set_clock != NULL)) {
		ret = config->ops->set_clock(dev, clock);
	} else {
		ret = sdhc_dwcmshc_set_clock_default(dev, clock);
	}

	if (ret == 0) {
		host->clock = clock;
	}

	return ret;
}

static void sdhc_dwcmshc_cmd_done(mm_reg_t base, struct sdhc_command *cmd)
{
	memset(cmd->response, 0, sizeof(cmd->response));

	if ((cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) == SD_RSP_TYPE_R2) {
		/*
		 * SDHCI stores R2 bits [135:8] across RESP01..RESP67 (LSB to MSB).
		 * Shift left by 8 bits into Zephyr's little-endian word order
		 * (response[3] = bits [127:96], response[0] = bits [31:0]).
		 */
		uint32_t r0 = sdhc_dwcmshc_read32(base, SDHCI_RESPONSE);
		uint32_t r1 = sdhc_dwcmshc_read32(base, SDHCI_RESPONSE + 4U);
		uint32_t r2 = sdhc_dwcmshc_read32(base, SDHCI_RESPONSE + 8U);
		uint32_t r3 = sdhc_dwcmshc_read32(base, SDHCI_RESPONSE + 12U);

		cmd->response[3] = (r3 << 8U) | (r2 >> 24U);
		cmd->response[2] = (r2 << 8U) | (r1 >> 24U);
		cmd->response[1] = (r1 << 8U) | (r0 >> 24U);
		cmd->response[0] = r0 << 8U;
	} else {
		cmd->response[0] = sdhc_dwcmshc_read32(base, SDHCI_RESPONSE);
	}
}

static uint16_t sdhc_dwcmshc_cmd_flags(const struct sdhc_command *cmd, bool has_data)
{
	uint16_t flags;

	switch (cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) {
	case SD_RSP_TYPE_NONE:
		flags = SDHCI_CMD_RESP_NONE;
		break;
	case SD_RSP_TYPE_R2:
		flags = SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC;
		break;
	case SD_RSP_TYPE_R3:
	case SD_RSP_TYPE_R4:
		flags = SDHCI_CMD_RESP_SHORT;
		break;
	case SD_RSP_TYPE_R1b:
	case SD_RSP_TYPE_R5b:
		flags = SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX;
		break;
	default:
		flags = SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX;
		break;
	}

	if (has_data) {
		flags |= SDHCI_CMD_DATA;
	}

	return flags;
}

static void sdhc_dwcmshc_transfer_pio(mm_reg_t base, struct sdhc_data *sd_data, bool is_read,
				      uint32_t block)
{
	uint8_t *buf = (uint8_t *)sd_data->data + ((size_t)block * sd_data->block_size);

	for (uint32_t i = 0U; i < sd_data->block_size; i += (uint32_t)sizeof(uint32_t)) {
		uint32_t word;
		size_t len = MIN(sizeof(uint32_t), (size_t)(sd_data->block_size - i));

		if (is_read) {
			word = sdhc_dwcmshc_read32(base, SDHCI_BUFFER);
			memcpy(buf + i, &word, len);
		} else {
			word = 0U;
			memcpy(&word, buf + i, len);
			sdhc_dwcmshc_write32(base, word, SDHCI_BUFFER);
		}
	}
}

static bool sdhc_dwcmshc_boundary_ok(uintptr_t addr, size_t len)
{
	return ((addr | (SDHCI_DWCMSHC_BOUNDARY - 1U)) ==
		((addr + len - 1U) | (SDHCI_DWCMSHC_BOUNDARY - 1U)));
}

static bool sdhc_dwcmshc_adma2_desc_addressable(const struct sdhc_dwcmshc_host *host)
{
	uintptr_t addr = (uintptr_t)host->adma_desc;
	uintptr_t max_addr = UINT32_MAX - (sizeof(host->adma_desc) - 1U);

	return IS_ALIGNED(addr, SDHCI_ADMA2_ALIGN) && (addr <= max_addr);
}

static void sdhc_dwcmshc_select_transfer_mode(struct sdhc_dwcmshc_host *host)
{
	const char *pio_reason = NULL;
	bool adma2_cap = (host->caps & SDHCI_CAP_ADMA2) != 0U;

	host->flags &= ~SDHCI_HOST_USE_ADMA2;

	if (!IS_ENABLED(CONFIG_SDHC_DWCMSHC_ADMA2)) {
		pio_reason = "disabled by Kconfig";
	} else if (SDHCI_GET_VERSION(host->version) < SDHCI_SPEC_200) {
		pio_reason = "SDHCI version is older than 2.0";
	} else if (!adma2_cap) {
		pio_reason = "controller capability is absent";
	} else if ((host->quirks & SDHCI_QUIRK_BROKEN_ADMA2) != 0U) {
		pio_reason = "platform marks ADMA2 broken";
	} else if (!sdhc_dwcmshc_adma2_desc_addressable(host)) {
		pio_reason = "descriptor table is not 32-bit DMA addressable";
	} else {
		host->flags |= SDHCI_HOST_USE_ADMA2;
	}

	if ((host->flags & SDHCI_HOST_USE_ADMA2) != 0U) {
		LOG_DBG("transfer engine: ADMA2 (policy=allow cap=%u quirks=0x%08x desc=%p)",
			adma2_cap, host->quirks, host->adma_desc);
	} else {
		LOG_DBG("transfer engine: PIO (%s; policy=%s cap=%u quirks=0x%08x desc=%p)",
			pio_reason, IS_ENABLED(CONFIG_SDHC_DWCMSHC_ADMA2) ? "allow" : "force-pio",
			adma2_cap, host->quirks, host->adma_desc);
	}
}

/*
 * ADMA2 reads invalidate the data cache over the buffer, so only a buffer on whole cache
 * lines takes ADMA2: an invalidate would discard dirty data sharing a partial line.
 */
static bool sdhc_dwcmshc_dma_buffer_ok(const void *buf, size_t len)
{
	size_t line = MAX(sys_cache_data_line_size_get(), (size_t)SDHCI_ADMA2_ALIGN);

	return IS_ALIGNED((uintptr_t)buf, line) && IS_ALIGNED(len, line);
}

static int sdhc_dwcmshc_prepare_adma(const struct device *dev, struct sdhc_data *sd_data,
				     size_t total_len)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uintptr_t addr = (uintptr_t)sd_data->data;
	size_t len = total_len;
	size_t desc = 0U;

	if (!sdhc_dwcmshc_dma_buffer_ok(sd_data->data, len)) {
		LOG_DBG("ADMA2 buffer %p, %zu bytes, is not on whole cache lines", sd_data->data,
			len);
		return -EINVAL;
	}
	if ((addr > UINT32_MAX) || ((len - 1U) > (size_t)(UINT32_MAX - addr))) {
		LOG_DBG("ADMA2 buffer is not 32-bit DMA addressable: buf=%p len=%zu", sd_data->data,
			len);
		return -ERANGE;
	}

	memset(host->adma_desc, 0, sizeof(host->adma_desc));

	while (len > 0U) {
		size_t chunk = MIN(len, (size_t)SDHCI_ADMA2_MAX_LEN);

		if (!sdhc_dwcmshc_boundary_ok(addr, chunk)) {
			chunk = SDHCI_DWCMSHC_BOUNDARY - (addr & (SDHCI_DWCMSHC_BOUNDARY - 1U));
		}

		if (desc >= ARRAY_SIZE(host->adma_desc)) {
			LOG_DBG("ADMA2 descriptor table exhausted: buf=%p remaining=%zu desc=%zu",
				sd_data->data, len, desc);
			return -ENOMEM;
		}

		host->adma_desc[desc].cmd = sys_cpu_to_le16(SDHCI_ADMA2_VALID | SDHCI_ADMA2_TRAN);
		host->adma_desc[desc].len =
			sys_cpu_to_le16((chunk == SDHCI_ADMA2_MAX_LEN) ? 0U : (uint16_t)chunk);
		host->adma_desc[desc].addr = sys_cpu_to_le32((uint32_t)addr);

		addr += chunk;
		len -= chunk;
		desc++;
	}

	host->adma_desc[desc - 1U].cmd |= sys_cpu_to_le16(SDHCI_ADMA2_END | SDHCI_ADMA2_INT);
	sys_cache_data_flush_range(host->adma_desc, sizeof(host->adma_desc));

	return 0;
}

static bool sdhc_dwcmshc_setup_data(const struct device *dev, const struct sdhc_command *cmd,
				    struct sdhc_data *data, bool is_read, size_t len)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint16_t mode = SDHCI_TRNS_BLK_CNT_EN;
	bool use_adma = false;

	sdhc_dwcmshc_write8(base, SDHCI_DATA_TIMEOUT_MAX, SDHCI_TIMEOUT_CONTROL);
	/* The SD stack leaves the stop command of CMD18 and CMD25 to the host. */
	if (sdhc_dwcmshc_is_open_ended(cmd)) {
		mode |= SDHCI_TRNS_MULTI | SDHCI_TRNS_AUTO_CMD12;
	} else if (data->blocks > 1U) {
		mode |= SDHCI_TRNS_MULTI;
	} else {
		/* Single-block transfer leaves SDHCI_TRNS_MULTI cleared. */
	}

	if (is_read) {
		mode |= SDHCI_TRNS_READ;
	}

	if ((host->flags & SDHCI_HOST_USE_ADMA2) != 0U) {
		int ret = sdhc_dwcmshc_prepare_adma(dev, data, len);

		if (ret == 0) {
			uint8_t ctrl = sdhc_dwcmshc_read8(base, SDHCI_HOST_CONTROL);

			use_adma = true;
			ctrl &= (uint8_t)~SDHCI_CTRL_DMA_MASK;
			ctrl |= SDHCI_CTRL_ADMA32;
			sdhc_dwcmshc_write8(base, ctrl, SDHCI_HOST_CONTROL);
			sdhc_dwcmshc_write32(base, (uint32_t)(uintptr_t)host->adma_desc,
					     SDHCI_ADMA_ADDRESS);
			mode |= SDHCI_TRNS_DMA;
			if (is_read) {
				sys_cache_data_invd_range(data->data, len);
			} else {
				sys_cache_data_flush_range(data->data, len);
			}
		} else {
			LOG_DBG("CMD%u ADMA2 preparation failed (%d), falling back to PIO",
				cmd->opcode, ret);
		}
	}

	sdhc_dwcmshc_write16(base, SDHCI_MAKE_BLKSZ(SDHCI_DEFAULT_BOUNDARY_ARG, data->block_size),
			     SDHCI_BLOCK_SIZE);
	sdhc_dwcmshc_write16(base, (uint16_t)data->blocks, SDHCI_BLOCK_COUNT);
	sdhc_dwcmshc_write16(base, mode, SDHCI_TRANSFER_MODE);

	return use_adma;
}

static int sdhc_dwcmshc_transfer_data(const struct device *dev, struct sdhc_data *sd_data,
				      bool is_read, bool use_adma, uint32_t *status)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint32_t ready = is_read ? SDHCI_INT_DATA_AVAIL : SDHCI_INT_SPACE_AVAIL;
	uint32_t present = is_read ? SDHCI_DATA_AVAILABLE : SDHCI_SPACE_AVAILABLE;
	k_timepoint_t deadline = sys_timepoint_calc(
		sdhc_dwcmshc_request_timeout(sd_data->timeout_ms, SDHCI_XFER_TIMEOUT_US));
	uint32_t block = 0U;
	int ret = 0;

	/* PIO moves a block each time the buffer holds one, or has room for one. */
	while (!use_adma && (block < sd_data->blocks)) {
		k_event_clear(&host->irq_event, ready);
		if ((sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE) & present) != 0U) {
			sdhc_dwcmshc_transfer_pio(base, sd_data, is_read, block);
			block++;
			continue;
		}
		ret = sdhc_dwcmshc_wait_event(host, ready, sys_timepoint_timeout(deadline), status);
		if (ret != 0) {
			break;
		}
	}

	if (ret == 0) {
		ret = sdhc_dwcmshc_wait_event(host, SDHCI_INT_DATA_END,
					      sys_timepoint_timeout(deadline), status);
	}
	if (ret == 0) {
		return 0;
	}

	if ((*status & SDHCI_INT_ERROR) != 0U) {
		LOG_ERR("transfer error status 0x%08x adma 0x%02x", *status,
			sdhc_dwcmshc_read8(base, SDHCI_ADMA_ERR_STAT));
	} else {
		LOG_ERR("data transfer timeout: %s blocks=%u/%u blksz=%u engine=%s",
			is_read ? "read" : "write", use_adma ? sd_data->blocks : block,
			sd_data->blocks, sd_data->block_size, use_adma ? "ADMA2" : "PIO");
	}

	return ret;
}

static int sdhc_dwcmshc_wait_inhibit(mm_reg_t base, const struct sdhc_command *cmd,
				     const struct sdhc_data *data)
{
	uint32_t mask = SDHCI_CMD_INHIBIT;
	int ret;

	if (data != NULL) {
		mask |= SDHCI_DATA_INHIBIT;
	}

	/* A stop command must be issued while the current data transfer still owns DAT. */
	if (cmd->opcode == SD_STOP_TRANSMISSION) {
		mask &= ~SDHCI_DATA_INHIBIT;
	}

	ret = sdhc_dwcmshc_wait_inhibit_clear(
		base, mask,
		sdhc_dwcmshc_request_timeout(cmd->timeout_ms, SDHCI_CMD_INHIBIT_TIMEOUT_US));
	if (ret != 0) {
		LOG_WRN("CMD%u inhibit wait timed out: mask=0x%08x present=0x%08x", cmd->opcode,
			mask, sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE));
	}

	return ret;
}

/* An R1b command ends its busy period with Transfer Complete. */
static int sdhc_dwcmshc_wait_busy(const struct device *dev, int32_t timeout_ms, uint32_t *status)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	int ret = sdhc_dwcmshc_wait_event(
		sdhc_dwcmshc_get_host(dev), SDHCI_INT_DATA_END,
		sdhc_dwcmshc_request_timeout(timeout_ms, SDHCI_READ_STATUS_TIMEOUT_US), status);

	if ((ret == -ETIMEDOUT) && ((*status & SDHCI_INT_ERROR) == 0U)) {
		uint32_t present = sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE);

		/* Without Transfer Complete, a released DAT0 still ends the busy period. */
		if (((present & SDHCI_DATA_INHIBIT) == 0U) &&
		    ((present & SDHCI_DATA_0_LVL) != 0U)) {
			LOG_DBG("busy ended without Transfer Complete");
			return 0;
		}
	}

	return ret;
}

static void sdhc_dwcmshc_log_request_error(const struct device *dev, const struct sdhc_command *cmd,
					   const struct sdhc_data *data, bool is_read,
					   bool is_tuning, int ret, uint32_t status)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);

	if (sdhc_dwcmshc_is_probe_timeout(data, is_tuning, status)) {
		LOG_DBG("CMD%u got no response: arg=0x%08x ret=%d", cmd->opcode, cmd->arg, ret);
		return;
	}

	LOG_ERR("CMD%u failed: arg=0x%08x rsp=%s data=%s blocks=%u blksz=%u ret=%d", cmd->opcode,
		cmd->arg, sdhc_dwcmshc_response_name(cmd->response_type),
		(data != NULL) ? (is_read ? "read" : "write") : (is_tuning ? "tuning" : "none"),
		(data != NULL) ? data->blocks : 0U, (data != NULL) ? data->block_size : 0U, ret);
	LOG_ERR("CMD%u regs: status=0x%08x present=0x%08x clk=0x%04x pwr=0x%02x hc=0x%02x "
		"hc2=0x%04x adma=0x%02x",
		cmd->opcode, status, sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE),
		sdhc_dwcmshc_read16(base, SDHCI_CLOCK_CONTROL),
		sdhc_dwcmshc_read8(base, SDHCI_POWER_CONTROL),
		sdhc_dwcmshc_read8(base, SDHCI_HOST_CONTROL),
		sdhc_dwcmshc_read16(base, SDHCI_HOST_CONTROL2),
		sdhc_dwcmshc_read8(base, SDHCI_ADMA_ERR_STAT));
	LOG_ERR("CMD%u command regs: arg=0x%08x cmd=0x%04x resp0=0x%08x int_en=0x%08x "
		"sig_en=0x%08x timeout=0x%02x",
		cmd->opcode, sdhc_dwcmshc_read32(base, SDHCI_ARGUMENT),
		sdhc_dwcmshc_read16(base, SDHCI_COMMAND),
		sdhc_dwcmshc_read32(base, SDHCI_RESPONSE),
		sdhc_dwcmshc_read32(base, SDHCI_INT_ENABLE),
		sdhc_dwcmshc_read32(base, SDHCI_SIGNAL_ENABLE),
		sdhc_dwcmshc_read8(base, SDHCI_TIMEOUT_CONTROL));

	if ((config->ops != NULL) && (config->ops->dump_regs != NULL)) {
		config->ops->dump_regs(dev, "request error");
	}
}

int sdhc_dwcmshc_reset(const struct device *dev)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	int ret;

	(void)k_mutex_lock(&host->lock, K_FOREVER);
	ret = sdhc_dwcmshc_reset_all_locked(dev);
	k_mutex_unlock(&host->lock);

	return ret;
}

static int sdhc_dwcmshc_do_request(const struct device *dev, struct sdhc_command *cmd,
				   struct sdhc_data *data)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	bool is_tuning = sdhc_dwcmshc_is_tuning_cmd(cmd->opcode);
	bool is_read = (data != NULL) && sdhc_dwcmshc_is_read_cmd(cmd);
	bool is_busy = (cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) == SD_RSP_TYPE_R1b;
	bool use_adma = false;
	size_t data_len = (data != NULL) ? ((size_t)data->block_size * (size_t)data->blocks) : 0U;
	uint32_t int_mask = SDHCI_INT_RESPONSE;
	uint32_t status = 0U;
	uint16_t flags;
	int ret;

	/* Wait until the command path, and the data path when used, can accept a request. */
	ret = sdhc_dwcmshc_wait_inhibit(base, cmd, data);
	if (ret != 0) {
		goto error;
	}
	/* Discard status left by the previous request before programming this one. */
	sdhc_dwcmshc_write32(base, SDHCI_INT_ALL_MASK, SDHCI_INT_STATUS);
	k_event_clear(&host->irq_event, SDHCI_INT_ALL_MASK);

	/* Program the data path first; a failed ADMA2 setup falls back to PIO. */
	if (data != NULL) {
		use_adma = sdhc_dwcmshc_setup_data(dev, cmd, data, is_read, data_len);
	} else if (is_busy) {
		/* Busy responses use the data timeout counter even without a data payload. */
		sdhc_dwcmshc_write8(base, SDHCI_DATA_TIMEOUT_MAX, SDHCI_TIMEOUT_CONTROL);
	} else {
		/* Non-data, non-busy commands require no data-path setup. */
	}

	/* Tuning has a hardware-consumed data phase and completes on Buffer Read Ready. */
	if (is_tuning) {
		int_mask = SDHCI_INT_DATA_AVAIL;
	}

	/* A tuning command needs the DATA bit despite having no software data buffer. */
	flags = sdhc_dwcmshc_cmd_flags(cmd, (data != NULL) || is_tuning);

	LOG_DBG("CMD%u send: arg=0x%08x rsp=%s flags=0x%02x timeout=%d ms", cmd->opcode, cmd->arg,
		sdhc_dwcmshc_response_name(cmd->response_type), flags, cmd->timeout_ms);
	if (data != NULL) {
		LOG_DBG("CMD%u data: %s blocks=%u blksz=%u bytes=%zu engine=%s mode=0x%04x "
			"timeout=%d ms",
			cmd->opcode, is_read ? "read" : "write", data->blocks, data->block_size,
			data_len, use_adma ? "ADMA2" : "PIO",
			sdhc_dwcmshc_read16(base, SDHCI_TRANSFER_MODE), data->timeout_ms);
	} else if (is_tuning) {
		LOG_DBG("CMD%u data: tuning blksz=%u mode=0x%04x", cmd->opcode,
			sdhc_dwcmshc_read16(base, SDHCI_BLOCK_SIZE) & 0xfffU,
			sdhc_dwcmshc_read16(base, SDHCI_TRANSFER_MODE));
	} else {
		/* No data payload to trace. */
	}

	/* Start the command only after all transfer registers have been programmed. */
	sdhc_dwcmshc_write32(base, cmd->arg, SDHCI_ARGUMENT);
	sdhc_dwcmshc_write16(base, SDHCI_MAKE_CMD(cmd->opcode, flags), SDHCI_COMMAND);

	if (data != NULL) {
		/*
		 * The response stays in place until the next command, and Auto CMD12 reports in
		 * a register of its own: a data command waits once, for the end of its data.
		 */
		ret = sdhc_dwcmshc_transfer_data(dev, data, is_read, use_adma, &status);
		if (ret != 0) {
			goto error;
		}
		if (use_adma && is_read) {
			sys_cache_data_invd_range(data->data, data_len);
		}
		data->bytes_xfered = (unsigned int)data_len;
		LOG_DBG("CMD%u data done: %s bytes=%u engine=%s", cmd->opcode,
			is_read ? "read" : "write", data->bytes_xfered, use_adma ? "ADMA2" : "PIO");
	} else {
		/* Wait for command completion, or Buffer Read Ready for tuning commands. */
		ret = sdhc_dwcmshc_wait_event(
			host, int_mask,
			sdhc_dwcmshc_request_timeout(cmd->timeout_ms, SDHCI_READ_STATUS_TIMEOUT_US),
			&status);
		if (ret != 0) {
			goto error;
		}
	}

	if ((cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) != SD_RSP_TYPE_NONE) {
		sdhc_dwcmshc_cmd_done(base, cmd);
	}

	if ((cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) == SD_RSP_TYPE_R2) {
		LOG_DBG("CMD%u done: rsp=%08x:%08x:%08x:%08x cmd_status=0x%08x present=0x%08x",
			cmd->opcode, cmd->response[3], cmd->response[2], cmd->response[1],
			cmd->response[0], status, sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE));
	} else {
		LOG_DBG("CMD%u done: rsp=0x%08x cmd_status=0x%08x present=0x%08x", cmd->opcode,
			cmd->response[0], status, sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE));
	}

	if (is_busy && (data == NULL)) {
		ret = sdhc_dwcmshc_wait_busy(dev, cmd->timeout_ms, &status);
		if (ret != 0) {
			goto error;
		}
		LOG_DBG("CMD%u busy released: present=0x%08x", cmd->opcode,
			sdhc_dwcmshc_read32(base, SDHCI_PRESENT_STATE));
	}

	sdhc_dwcmshc_write32(base, SDHCI_INT_ALL_MASK, SDHCI_INT_STATUS);
	return 0;

error:
	/* Preserve diagnostics before clearing status and resetting the affected state machines. */
	sdhc_dwcmshc_log_request_error(dev, cmd, data, is_read, is_tuning, ret, status);
	sdhc_dwcmshc_write32(base, SDHCI_INT_ALL_MASK, SDHCI_INT_STATUS);
	(void)sdhc_dwcmshc_reset_mask(dev, SDHCI_RESET_CMD);
	if ((data != NULL) || is_tuning || is_busy) {
		(void)sdhc_dwcmshc_reset_mask(dev, SDHCI_RESET_DATA);
	}
	return ret;
}

int sdhc_dwcmshc_request(const struct device *dev, struct sdhc_command *cmd, struct sdhc_data *data)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	int ret = 0;

	if (cmd == NULL) {
		return -EINVAL;
	}

	/* Reject incomplete or out-of-range data requests before touching controller state. */
	if (data != NULL) {
		if ((data->data == NULL) || (data->block_size == 0U) ||
		    (data->block_size > SDHCI_MAX_BLOCK_SIZE) || (data->blocks == 0U) ||
		    (data->blocks > UINT16_MAX)) {
			LOG_ERR("CMD%u rejected: invalid data buf=%p blocks=%u blksz=%u",
				cmd->opcode, data->data, data->blocks, data->block_size);
			return -EINVAL;
		}
	}

	(void)k_mutex_lock(&host->lock, K_FOREVER);

	for (uint32_t attempt = 0U; attempt <= cmd->retries; attempt++) {
		ret = sdhc_dwcmshc_do_request(dev, cmd, data);
		if (ret == 0) {
			break;
		}

		/*
		 * A failed open-ended transfer gets no Auto CMD12, which leaves the card
		 * sending or receiving until CMD12 aborts it.
		 */
		if ((data != NULL) && sdhc_dwcmshc_is_open_ended(cmd)) {
			struct sdhc_command stop = {
				.opcode = SD_STOP_TRANSMISSION,
				.response_type = SD_RSP_TYPE_R1b,
				.timeout_ms = SDHCI_STOP_TIMEOUT_MS,
			};

			(void)sdhc_dwcmshc_do_request(dev, &stop, NULL);
		}
	}

	k_mutex_unlock(&host->lock);

	return ret;
}

static int sdhc_dwcmshc_apply_io(const struct device *dev, struct sdhc_io *ios)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	struct sdhc_io previous_io = host->ios;
	uint32_t target_clock;
	uint8_t pwr = 0U;
	uint8_t ctrl;
	uint16_t ctrl2;
	uint16_t clk;
	int ret;

	if ((ios->clock != 0U) &&
	    ((ios->clock > config->max_bus_freq) || (ios->clock < config->min_bus_freq))) {
		LOG_ERR("clock %u outside supported range [%u, %u]", ios->clock,
			config->min_bus_freq, config->max_bus_freq);
		return -EINVAL;
	}

	LOG_DBG("clock %u->%u timing %s->%s width %u->%u", previous_io.clock, ios->clock,
		sdhc_dwcmshc_timing_name(previous_io.timing), sdhc_dwcmshc_timing_name(ios->timing),
		previous_io.bus_width, ios->bus_width);
	LOG_DBG("voltage %u->%u mV power %s->%s",
		sdhc_dwcmshc_voltage_mv(previous_io.signal_voltage),
		sdhc_dwcmshc_voltage_mv(ios->signal_voltage),
		sdhc_dwcmshc_power_name(previous_io.power_mode),
		sdhc_dwcmshc_power_name(ios->power_mode));

	/* Select the voltage encoding for the SDHCI power control register. */
	if (ios->signal_voltage == SD_VOL_1_8_V) {
		pwr = SDHCI_POWER_180;
	} else if (ios->signal_voltage == SD_VOL_3_0_V) {
		pwr = SDHCI_POWER_300;
	} else {
		pwr = SDHCI_POWER_330;
	}

	/*
	 * Power the card up again from a reset controller, as Linux sdhci_reinit() does,
	 * so no timing, tuning or strobe setting survives a power cycle of the card.
	 */
	if (ios->power_mode == SDHC_POWER_OFF) {
		ret = sdhc_dwcmshc_reset_all_locked(dev);
		if (ret != 0) {
			return ret;
		}
	}

	/* Apply bus power before enabling the card clock; power off keeps the clock stopped. */
	if (ios->power_mode == SDHC_POWER_OFF) {
		sdhc_dwcmshc_write8(base, 0U, SDHCI_POWER_CONTROL);
		target_clock = 0U;
	} else {
		sdhc_dwcmshc_write8(base, pwr | SDHCI_POWER_ON, SDHCI_POWER_CONTROL);
		target_clock = ios->clock;
	}

	/* Make the requested timing available while the platform configures its clock. */
	host->ios = *ios;
	if (target_clock != host->clock) {
		ret = sdhc_dwcmshc_set_clock(dev, target_clock);
		if (ret != 0) {
			LOG_ERR("set_io clock change %u->%u failed: %d", previous_io.clock,
				target_clock, ret);
			host->ios = previous_io;
			return ret;
		}
	}

	/* Set the data bus width. */
	ctrl = sdhc_dwcmshc_read8(base, SDHCI_HOST_CONTROL);
	if (ios->bus_width == SDHC_BUS_WIDTH8BIT) {
		ctrl &= (uint8_t)~SDHCI_CTRL_4BITBUS;
		ctrl |= SDHCI_CTRL_8BITBUS;
	} else {
		ctrl &= (uint8_t)~SDHCI_CTRL_8BITBUS;
		if (ios->bus_width == SDHC_BUS_WIDTH4BIT) {
			ctrl |= SDHCI_CTRL_4BITBUS;
		} else {
			ctrl &= (uint8_t)~SDHCI_CTRL_4BITBUS;
		}
	}

	/* Enable the SDHCI high-speed mode for every non-legacy timing. */
	if (ios->timing != SDHC_TIMING_LEGACY) {
		ctrl |= SDHCI_CTRL_HISPD;
	} else {
		ctrl &= (uint8_t)~SDHCI_CTRL_HISPD;
	}
	sdhc_dwcmshc_write8(base, ctrl, SDHCI_HOST_CONTROL);

	/* Select the UHS-I or MMC signaling mode and 1.8V signaling state. */
	ctrl2 = sdhc_dwcmshc_read16(base, SDHCI_HOST_CONTROL2);
	ctrl2 &= (uint16_t)~(SDHCI_CTRL_UHS_MASK | SDHCI_CTRL_VDD_180);
	if (ios->signal_voltage == SD_VOL_1_8_V) {
		ctrl2 |= SDHCI_CTRL_VDD_180;
	}
	switch (ios->timing) {
	case SDHC_TIMING_HS400:
		ctrl2 |= SDHCI_CTRL_UHS_HS400;
		break;
	case SDHC_TIMING_HS200:
	case SDHC_TIMING_SDR104:
		ctrl2 |= SDHCI_CTRL_UHS_SDR104;
		break;
	case SDHC_TIMING_SDR50:
		ctrl2 |= SDHCI_CTRL_UHS_SDR50;
		break;
	case SDHC_TIMING_DDR50:
	case SDHC_TIMING_DDR52:
		ctrl2 |= SDHCI_CTRL_UHS_DDR50;
		break;
	/* U-Boot and Linux dwcmshc select SDR25 for high speed as well. */
	case SDHC_TIMING_HS:
	case SDHC_TIMING_SDR25:
		ctrl2 |= SDHCI_CTRL_UHS_SDR25;
		break;
	default:
		ctrl2 |= SDHCI_CTRL_UHS_SDR12;
		break;
	}

	/*
	 * Change the speed mode with the card clock stopped, as Linux sdhci_set_ios() does.
	 * Written to a running clock, it can leave the first write failing its CRC status.
	 */
	clk = sdhc_dwcmshc_read16(base, SDHCI_CLOCK_CONTROL);
	sdhc_dwcmshc_write16(base, clk & (uint16_t)~SDHCI_CLOCK_CARD_EN, SDHCI_CLOCK_CONTROL);
	sdhc_dwcmshc_write16(base, ctrl2, SDHCI_HOST_CONTROL2);
	sdhc_dwcmshc_write16(base, clk, SDHCI_CLOCK_CONTROL);

	/* Apply SoC-specific settings after the common host controls are programmed. */
	if ((config->ops != NULL) && (config->ops->set_ios_post != NULL)) {
		config->ops->set_ios_post(dev, ios);
	}
	LOG_DBG("done: clock=%u timing=%s width=%u voltage=%u mV power=%s", host->clock,
		sdhc_dwcmshc_timing_name(host->ios.timing), host->ios.bus_width,
		sdhc_dwcmshc_voltage_mv(host->ios.signal_voltage),
		sdhc_dwcmshc_power_name(host->ios.power_mode));
	LOG_DBG("regs: clk=0x%04x pwr=0x%02x hc=0x%02x hc2=0x%04x",
		sdhc_dwcmshc_read16(base, SDHCI_CLOCK_CONTROL),
		sdhc_dwcmshc_read8(base, SDHCI_POWER_CONTROL),
		sdhc_dwcmshc_read8(base, SDHCI_HOST_CONTROL),
		sdhc_dwcmshc_read16(base, SDHCI_HOST_CONTROL2));

	return 0;
}

int sdhc_dwcmshc_set_io(const struct device *dev, struct sdhc_io *ios)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	int ret;

	if (ios == NULL) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&host->lock, K_FOREVER);
	ret = sdhc_dwcmshc_apply_io(dev, ios);
	k_mutex_unlock(&host->lock);

	return ret;
}

int sdhc_dwcmshc_get_card_present(const struct device *dev)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);

	if ((config->ops != NULL) && (config->ops->card_detect != NULL)) {
		return config->ops->card_detect(dev);
	}

	if (config->non_removable) {
		return 1;
	}

	return ((sdhc_dwcmshc_read32(DEVICE_MMIO_GET(dev), SDHCI_PRESENT_STATE) &
		 SDHCI_CARD_INSERTED) != 0U)
		       ? 1
		       : 0;
}

static int sdhc_dwcmshc_tune(const struct device *dev)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint16_t blksz;
	uint16_t ctrl;
	int ret = -ETIMEDOUT;

	if (host->ios.timing != SDHC_TIMING_HS200) {
		return -EINVAL;
	}

	/* HS200 is eMMC only: CMD21 returns 128 bytes on an 8-bit bus and 64 on a 4-bit one. */
	blksz = (host->ios.bus_width == SDHC_BUS_WIDTH8BIT) ? 128U : 64U;
	ctrl = sdhc_dwcmshc_read16(base, SDHCI_HOST_CONTROL2);
	ctrl |= SDHCI_CTRL_EXEC_TUNING;
	sdhc_dwcmshc_write16(base, ctrl, SDHCI_HOST_CONTROL2);
	LOG_DBG("tuning start: CMD%u clock=%u timing=%s width=%u ctrl2=0x%04x",
		MMC_SEND_TUNING_BLOCK, host->clock, sdhc_dwcmshc_timing_name(host->ios.timing),
		host->ios.bus_width, ctrl);

	for (uint32_t i = 0U; i < SDHCI_TUNING_MAX_LOOPS; i++) {
		struct sdhc_command cmd = {
			.opcode = MMC_SEND_TUNING_BLOCK,
			.arg = 0U,
			.response_type = SD_RSP_TYPE_R1,
			.timeout_ms = SDHCI_TUNING_TIMEOUT_MS,
		};

		sdhc_dwcmshc_write16(base, SDHCI_MAKE_BLKSZ(SDHCI_DEFAULT_BOUNDARY_ARG, blksz),
				     SDHCI_BLOCK_SIZE);
		sdhc_dwcmshc_write16(base, SDHCI_TRNS_READ, SDHCI_TRANSFER_MODE);

		ret = sdhc_dwcmshc_do_request(dev, &cmd, NULL);
		if (ret != 0) {
			break;
		}

		ret = -ETIMEDOUT;
		ctrl = sdhc_dwcmshc_read16(base, SDHCI_HOST_CONTROL2);
		if ((ctrl & SDHCI_CTRL_EXEC_TUNING) == 0U) {
			if ((ctrl & SDHCI_CTRL_TUNED_CLK) != 0U) {
				LOG_DBG("tuning passed after %u attempts: ctrl2=0x%04x", i + 1U,
					ctrl);
				return 0;
			}
			break;
		}
	}

	/* Go back to the fixed sampling clock, as Linux sdhci_reset_tuning() does. */
	ctrl = sdhc_dwcmshc_read16(base, SDHCI_HOST_CONTROL2);
	ctrl &= (uint16_t)~(SDHCI_CTRL_EXEC_TUNING | SDHCI_CTRL_TUNED_CLK);
	sdhc_dwcmshc_write16(base, ctrl, SDHCI_HOST_CONTROL2);
	LOG_DBG("tuning failed: %d, ctrl2=0x%04x", ret, ctrl);
	return ret;
}

int sdhc_dwcmshc_execute_tuning(const struct device *dev)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	int ret;

	(void)k_mutex_lock(&host->lock, K_FOREVER);
	ret = sdhc_dwcmshc_tune(dev);
	k_mutex_unlock(&host->lock);

	return ret;
}

int sdhc_dwcmshc_card_busy(const struct device *dev)
{
	return ((sdhc_dwcmshc_read32(DEVICE_MMIO_GET(dev), SDHCI_PRESENT_STATE) &
		 SDHCI_DATA_0_LVL) == 0U)
		       ? 1
		       : 0;
}

int sdhc_dwcmshc_get_host_props(const struct device *dev, struct sdhc_host_props *props)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint32_t caps = host->caps;
	uint32_t caps1 = host->caps1;

	if (props == NULL) {
		return -EINVAL;
	}

	memset(props, 0, sizeof(*props));
	props->f_max = config->max_bus_freq;
	props->f_min = config->min_bus_freq;
	props->power_delay = config->power_delay_ms;
	props->bus_4_bit_support = config->bus_width >= 4U;
	props->hs200_support = config->mmc_hs200_1_8v;
	props->hs400_support = config->mmc_hs400_1_8v;
	props->hs400_enhanced_strobe_support = config->mmc_hs400_enhanced_strobe &&
					       (config->ops != NULL) &&
					       (config->ops->set_ios_post != NULL);
	props->host_caps.bus_8_bit_support =
		(config->bus_width >= 8U) || ((caps & SDHCI_CAP_8BIT) != 0U);
	props->host_caps.adma_2_support = (host->flags & SDHCI_HOST_USE_ADMA2) != 0U;
	props->host_caps.high_spd_support = (caps & SDHCI_CAP_HISPD) != 0U;
	props->host_caps.sdma_support = false;
	props->host_caps.vol_330_support = (caps & SDHCI_CAP_330) != 0U;
	props->host_caps.vol_300_support = (caps & SDHCI_CAP_300) != 0U;
	props->host_caps.vol_180_support =
		((caps & SDHCI_CAP_180) != 0U) || config->mmc_hs200_1_8v || config->mmc_hs400_1_8v;
	props->host_caps.sdr50_support = (caps1 & SDHCI_CAP1_SDR50) != 0U;
	props->host_caps.sdr104_support = (caps1 & SDHCI_CAP1_SDR104) != 0U;
	props->host_caps.ddr50_support = (caps1 & SDHCI_CAP1_DDR50) != 0U;
	props->host_caps.sd_base_clk = host->max_clk / 1000000U;

	return 0;
}

int sdhc_dwcmshc_init(const struct device *dev)
{
	mm_reg_t base;
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint8_t power = 0U;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);
	k_event_init(&host->irq_event);
	k_mutex_init(&host->lock);

	if ((config->ops != NULL) && (config->ops->init != NULL)) {
		ret = config->ops->init(dev);
		if (ret != 0) {
			return ret;
		}
	}

	host->version = sdhc_dwcmshc_read16(base, SDHCI_HOST_VERSION);
	host->caps = sdhc_dwcmshc_read32(base, SDHCI_CAPABILITIES);
	host->caps1 = sdhc_dwcmshc_read32(base, SDHCI_CAPABILITIES_1);
	if (host->max_clk == 0U) {
		if (SDHCI_GET_VERSION(host->version) >= SDHCI_SPEC_300) {
			host->max_clk =
				FIELD_GET(SDHCI_CAP_CLOCK_V3_BASE_MASK, host->caps) * 1000000U;
		} else {
			host->max_clk = FIELD_GET(SDHCI_CAP_CLOCK_BASE_MASK, host->caps) * 1000000U;
		}
	}
	if (host->max_clk == 0U) {
		host->max_clk = config->max_bus_freq;
	}
	if (SDHCI_GET_VERSION(host->version) >= SDHCI_SPEC_300) {
		host->clk_mul = (uint8_t)FIELD_GET(SDHCI_CLOCK_MUL_MASK, host->caps1);
	}
	LOG_DBG("host: version=0x%04x caps=0x%08x caps1=0x%08x max_clk=%u clk_mul=%u",
		host->version, host->caps, host->caps1, host->max_clk, host->clk_mul);

	ret = sdhc_dwcmshc_reset_all_locked(dev);
	if (ret != 0) {
		return ret;
	}
	sdhc_dwcmshc_select_transfer_mode(host);

	if ((host->caps & SDHCI_CAP_330) != 0U) {
		power = SDHCI_POWER_330;
	} else if ((host->caps & SDHCI_CAP_300) != 0U) {
		power = SDHCI_POWER_300;
	} else if ((host->caps & SDHCI_CAP_180) != 0U) {
		power = SDHCI_POWER_180;
	} else {
		power = 0U;
	}

	if (power != 0U) {
		power |= SDHCI_POWER_ON;
	}
	sdhc_dwcmshc_write8(base, power, SDHCI_POWER_CONTROL);
	if (config->irq_config_func != NULL) {
		config->irq_config_func(dev);
	}
	LOG_DBG("host initialized: power=0x%02x int_enable=0x%08x", power,
		sdhc_dwcmshc_read32(base, SDHCI_INT_ENABLE));

	return 0;
}
