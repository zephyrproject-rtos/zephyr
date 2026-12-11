/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Generic SD Host Controller Interface core for DesignWare Cores MSHC.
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

#define DWCMSHC_RESET_TIMEOUT_US       100000U
#define DWCMSHC_CLOCK_TIMEOUT_US       20000U
#define DWCMSHC_CMD_INHIBIT_TIMEOUT_US 200000U
#define DWCMSHC_XFER_TIMEOUT_US        10000000U
#define DWCMSHC_READ_STATUS_TIMEOUT_US 1000000U
#define DWCMSHC_STOP_TIMEOUT_MS        1000
#define DWCMSHC_POLL_SPIN_US           100U
#define DWCMSHC_TUNING_MAX_LOOPS       40U
#define DWCMSHC_TUNING_TIMEOUT_MS      100
#define DWCMSHC_INIT_CLOCK_CYCLES      74U
#define DWCMSHC_MIN_INIT_DELAY_US      1000U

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

int sdhc_dwcmshc_wait_inhibit_clear(const struct device *dev, uint32_t mask, k_timeout_t timeout)
{
	k_timepoint_t deadline = sys_timepoint_calc(timeout);
	k_timepoint_t spin_until = sys_timepoint_calc(K_USEC(DWCMSHC_POLL_SPIN_US));

	while ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) & mask) != 0U) {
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
	uint32_t matched =
		k_event_wait(&host->irq_event, mask | SDHC_REG_INT_ERROR, false, timeout);

	*status = k_event_test(&host->irq_event, SDHC_REG_INT_ALL_MASK);
	if ((*status & SDHC_REG_INT_ERROR) != 0U) {
		return ((*status & SDHC_REG_INT_ERR_TIMEOUT) != 0U) ? -ETIMEDOUT : -EIO;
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
	return (data == NULL) && !is_tuning && ((status & SDHC_REG_INT_ERR_CMD_TIMEOUT) != 0U);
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

/*
 * Program the SDHCI data timeout counter (TOUT_CTRL_R) from the requested timeout
 * and the controller's timeout clock, falling back to the maximum encoding when
 * the requested timeout or timeout clock is unspecified.
 */
static void sdhc_dwcmshc_set_data_timeout(const struct device *dev, int32_t timeout_ms)
{
	const struct sdhc_host_caps *caps = &sdhc_dwcmshc_get_host(dev)->standard.props.host_caps;
	uint8_t val = SDHC_REG_TIMEOUT_CTRL_MAX;

	if ((timeout_ms > 0) && (caps->timeout_clk_freq != 0U)) {
		uint64_t clk_hz = (uint64_t)caps->timeout_clk_freq *
				  ((caps->timeout_clk_unit != 0U) ? 1000000ULL : 1000ULL);
		uint64_t target_cycles = DIV_ROUND_UP((uint64_t)timeout_ms * clk_hz, 1000ULL);

		for (uint8_t i = 0U; i <= SDHC_REG_TIMEOUT_CTRL_MAX; i++) {
			if ((1ULL << (i + 13U)) >= target_cycles) {
				val = i;
				break;
			}
		}
	}

	sdhc_standard_write8(dev, SDHC_REG_TIMEOUT_CTRL, val);
}

int sdhc_dwcmshc_sw_reset(const struct device *dev, uint8_t mask)
{
	sdhc_standard_write8(dev, SDHC_REG_SW_RESET, mask);
	if (!WAIT_FOR((sdhc_standard_read8(dev, SDHC_REG_SW_RESET) & mask) == 0U,
		      DWCMSHC_RESET_TIMEOUT_US, k_busy_wait(1U))) {
		LOG_ERR("reset 0x%x timed out", mask);
		return -ETIMEDOUT;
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
static void sdhc_dwcmshc_enable_interrupts(const struct device *dev)
{
	uint32_t mask = SDHC_REG_INT_DATA_MASK | SDHC_REG_INT_CMD_MASK;

	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT_EN, mask);
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_SIG_EN, mask);
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT, SDHC_REG_INT_ALL_MASK);
}

static int sdhc_dwcmshc_reset_all_locked(const struct device *dev)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	int ret;

	ret = sdhc_dwcmshc_reset_mask(dev, SDHC_REG_SW_RESET_ALL);
	if (ret != 0) {
		return ret;
	}

	sdhc_dwcmshc_enable_interrupts(dev);
	host->clock_hz = 0U;

	return 0;
}

void sdhc_dwcmshc_isr(const struct device *dev)
{
	uint32_t status = sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_STAT);

	if (status != 0U) {
		/* Acknowledge first: the level-sensitive line has to drop before returning. */
		sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT, status);
		k_event_post(&sdhc_dwcmshc_get_host(dev)->irq_event, status);
	}
}

int sdhc_dwcmshc_enable_clk(const struct device *dev, uint16_t clk)
{
	clk |= SDHC_REG_CLOCK_CTRL_INT_CLK_EN;
	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, clk);

	if (!WAIT_FOR((sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL) &
		       SDHC_REG_CLOCK_CTRL_INT_CLK_STABLE) != 0U,
		      DWCMSHC_CLOCK_TIMEOUT_US, k_busy_wait(10U))) {
		LOG_ERR("internal clock never stabilised");
		return -ETIMEDOUT;
	}

	clk = sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL) | SDHC_REG_CLOCK_CTRL_SD_CLK_EN;
	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, clk);
	return 0;
}

uint16_t sdhc_dwcmshc_calc_clk(const struct sdhc_dwcmshc_host *host, uint32_t input_clk,
			       uint32_t clock_hz, uint32_t *divider)
{
	uint32_t clk_div;
	uint16_t clk = 0U;

	if ((host->version & SDHC_REG_HOST_CTRL_VER_SPEC_MASK) >=
	    SDHC_REG_HOST_CTRL_VER_SPEC_300) {
		if (host->clk_mul != 0U) {
			for (clk_div = 1U; clk_div < SDHC_REG_CLOCK_CTRL_MAX_DIV_PROG; clk_div++) {
				if ((input_clk / clk_div) <= clock_hz) {
					break;
				}
			}
			clk = SDHC_REG_CLOCK_CTRL_CLK_GEN_SEL;
			clk_div--;
		} else if (input_clk <= clock_hz) {
			clk_div = 0U;
		} else {
			for (clk_div = 2U; clk_div < SDHC_REG_CLOCK_CTRL_MAX_DIV_V3;
			     clk_div += 2U) {
				if ((input_clk / clk_div) <= clock_hz) {
					break;
				}
			}
			clk_div >>= 1U;
		}
	} else {
		for (clk_div = 1U; clk_div < SDHC_REG_CLOCK_CTRL_MAX_DIV_V2; clk_div <<= 1U) {
			if ((input_clk / clk_div) <= clock_hz) {
				break;
			}
		}
		clk_div >>= 1U;
	}

	clk |= (uint16_t)((clk_div & SDHC_REG_CLOCK_CTRL_FREQ_SEL_MASK)
			  << SDHC_REG_CLOCK_CTRL_FREQ_SEL_SHIFT);
	clk |= (uint16_t)(((clk_div & SDHC_REG_CLOCK_CTRL_FREQ_SEL_UPPER_MASK) >>
			   SDHC_REG_CLOCK_CTRL_FREQ_SEL_BITS)
			  << SDHC_REG_CLOCK_CTRL_FREQ_SEL_UPPER_SHIFT);
	if (divider != NULL) {
		*divider = clk_div;
	}

	return clk;
}

static int sdhc_dwcmshc_set_clock_default(const struct device *dev, uint32_t clock_hz)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint32_t input_clk = host->max_clk;
	uint32_t clk_div;
	uint16_t clk;
	int ret;

	if (sdhc_dwcmshc_wait_inhibit_clear(
		    dev,
		    SDHC_REG_PRESENT_STATE_CMD_INHIBIT | SDHC_REG_PRESENT_STATE_DAT_INHIBIT,
		    K_USEC(DWCMSHC_CMD_INHIBIT_TIMEOUT_US)) != 0) {
		LOG_ERR("clock change to %u blocked, present=0x%08x", clock_hz,
			sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE));
		return -EBUSY;
	}

	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, 0U);
	if (clock_hz == 0U) {
		LOG_DBG("clock disabled");
		return 0;
	}

	clk = sdhc_dwcmshc_calc_clk(host, input_clk, clock_hz, &clk_div);

	ret = sdhc_dwcmshc_enable_clk(dev, clk);
	if (ret == 0) {
		LOG_DBG("clock request=%u input=%u div=%u ctrl=0x%04x", clock_hz, input_clk,
			clk_div, sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL));
	}

	return ret;
}

static int sdhc_dwcmshc_set_clock(const struct device *dev, uint32_t clock_hz)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	int ret;

	if ((config->ops != NULL) && (config->ops->set_clock != NULL)) {
		ret = config->ops->set_clock(dev, clock_hz);
	} else {
		ret = sdhc_dwcmshc_set_clock_default(dev, clock_hz);
	}

	if (ret == 0) {
		host->clock_hz = clock_hz;
	}

	return ret;
}

static void sdhc_dwcmshc_cmd_done(const struct device *dev, struct sdhc_command *cmd)
{
	memset(cmd->response, 0, sizeof(cmd->response));

	if ((cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) == SD_RSP_TYPE_R2) {
		/*
		 * SDHCI stores R2 bits [135:8] across RESP01..RESP67 (LSB to MSB).
		 * Shift left by 8 bits into Zephyr's little-endian word order
		 * (response[3] = bits [127:96], response[0] = bits [31:0]).
		 */
		uint32_t r0 = sdhc_standard_read32(dev, SDHC_REG_RESPONSE_0_1);
		uint32_t r1 = sdhc_standard_read32(dev, SDHC_REG_RESPONSE_2_3);
		uint32_t r2 = sdhc_standard_read32(dev, SDHC_REG_RESPONSE_4_5);
		uint32_t r3 = sdhc_standard_read32(dev, SDHC_REG_RESPONSE_6_7);

		cmd->response[3] = (r3 << 8U) | (r2 >> 24U);
		cmd->response[2] = (r2 << 8U) | (r1 >> 24U);
		cmd->response[1] = (r1 << 8U) | (r0 >> 24U);
		cmd->response[0] = r0 << 8U;
	} else {
		cmd->response[0] = sdhc_standard_read32(dev, SDHC_REG_RESPONSE_0_1);
	}
}

static uint16_t sdhc_dwcmshc_cmd_flags(const struct sdhc_command *cmd, bool has_data)
{
	uint16_t flags;

	switch (cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) {
	case SD_RSP_TYPE_NONE:
		flags = SDHC_REG_COMMAND_RESP_NONE;
		break;
	case SD_RSP_TYPE_R2:
		flags = SDHC_REG_COMMAND_RESP_136 | SDHC_REG_COMMAND_CRC_CHECK_EN;
		break;
	case SD_RSP_TYPE_R3:
	case SD_RSP_TYPE_R4:
		flags = SDHC_REG_COMMAND_RESP_48;
		break;
	case SD_RSP_TYPE_R1b:
	case SD_RSP_TYPE_R5b:
		flags = SDHC_REG_COMMAND_RESP_48_BUSY | SDHC_REG_COMMAND_CRC_CHECK_EN |
			SDHC_REG_COMMAND_INDEX_CHECK_EN;
		break;
	default:
		flags = SDHC_REG_COMMAND_RESP_48 | SDHC_REG_COMMAND_CRC_CHECK_EN |
			SDHC_REG_COMMAND_INDEX_CHECK_EN;
		break;
	}

	if (has_data) {
		flags |= SDHC_REG_COMMAND_DATA_PRESENT;
	}

	return flags;
}

static void sdhc_dwcmshc_transfer_pio(const struct device *dev, struct sdhc_data *sd_data,
				      bool is_read, uint32_t block)
{
	uint8_t *buf = (uint8_t *)sd_data->data + ((size_t)block * sd_data->block_size);

	for (uint32_t i = 0U; i < sd_data->block_size; i += (uint32_t)sizeof(uint32_t)) {
		uint32_t word;
		size_t len = MIN(sizeof(uint32_t), (size_t)(sd_data->block_size - i));

		if (is_read) {
			word = sdhc_standard_read32(dev, SDHC_REG_BUF_DATA_PORT);
			memcpy(buf + i, &word, len);
		} else {
			word = 0U;
			memcpy(&word, buf + i, len);
			sdhc_standard_write32(dev, SDHC_REG_BUF_DATA_PORT, word);
		}
	}
}

static bool sdhc_dwcmshc_boundary_ok(uintptr_t addr, size_t len)
{
	return ((addr | (DWCMSHC_ADMA2_BOUNDARY - 1U)) ==
		((addr + len - 1U) | (DWCMSHC_ADMA2_BOUNDARY - 1U)));
}

static bool sdhc_dwcmshc_adma2_desc_addressable(const struct sdhc_dwcmshc_host *host)
{
	uintptr_t addr = (uintptr_t)host->adma_desc;
	uintptr_t max_addr = UINT32_MAX - (sizeof(host->adma_desc) - 1U);

	return IS_ALIGNED(addr, SDHC_STANDARD_ADMA2_ALIGN) && (addr <= max_addr);
}

static void sdhc_dwcmshc_select_transfer_mode(struct sdhc_dwcmshc_host *host)
{
	const char *pio_reason = NULL;
	bool adma2_cap = host->standard.props.host_caps.adma_2_support != 0U;

	host->flags &= ~DWCMSHC_HOST_USE_ADMA2;

	if (!IS_ENABLED(CONFIG_SDHC_DWCMSHC_ADMA2)) {
		pio_reason = "disabled by Kconfig";
	} else if ((host->version & SDHC_REG_HOST_CTRL_VER_SPEC_MASK) <
		   SDHC_REG_HOST_CTRL_VER_SPEC_200) {
		pio_reason = "SDHCI version is older than 2.0";
	} else if (!adma2_cap) {
		pio_reason = "controller capability is absent";
	} else if ((host->quirks & DWCMSHC_QUIRK_BROKEN_ADMA2) != 0U) {
		pio_reason = "platform marks ADMA2 broken";
	} else if (!sdhc_dwcmshc_adma2_desc_addressable(host)) {
		pio_reason = "descriptor table is not 32-bit DMA addressable";
	} else {
		host->flags |= DWCMSHC_HOST_USE_ADMA2;
	}

	if ((host->flags & DWCMSHC_HOST_USE_ADMA2) != 0U) {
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
	size_t line = MAX(sys_cache_data_line_size_get(), (size_t)SDHC_STANDARD_ADMA2_ALIGN);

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
		size_t chunk = MIN(len, (size_t)SDHC_STANDARD_ADMA2_MAX_LEN);

		if (!sdhc_dwcmshc_boundary_ok(addr, chunk)) {
			chunk = DWCMSHC_ADMA2_BOUNDARY - (addr & (DWCMSHC_ADMA2_BOUNDARY - 1U));
		}

		if (desc >= ARRAY_SIZE(host->adma_desc)) {
			LOG_DBG("ADMA2 descriptor table exhausted: buf=%p remaining=%zu desc=%zu",
				sd_data->data, len, desc);
			return -ENOMEM;
		}

		host->adma_desc[desc].attr =
			sys_cpu_to_le16(SDHC_ADMA2_DESC_VALID | SDHC_ADMA2_DESC_TRAN);
		host->adma_desc[desc].len = sys_cpu_to_le16(
			(chunk == SDHC_STANDARD_ADMA2_MAX_LEN) ? 0U : (uint16_t)chunk);
		host->adma_desc[desc].addr = sys_cpu_to_le32((uint32_t)addr);

		addr += chunk;
		len -= chunk;
		desc++;
	}

	host->adma_desc[desc - 1U].attr |=
		sys_cpu_to_le16(SDHC_ADMA2_DESC_END | SDHC_ADMA2_DESC_INT);
	sys_cache_data_flush_range(host->adma_desc, sizeof(host->adma_desc));

	return 0;
}

static bool sdhc_dwcmshc_setup_data(const struct device *dev, const struct sdhc_command *cmd,
				    struct sdhc_data *data, bool is_read, size_t len,
				    uint16_t *xfer_mode)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint16_t mode = SDHC_REG_TRANSFER_MODE_BLK_CNT_EN;
	bool use_adma = false;

	sdhc_dwcmshc_set_data_timeout(dev, data->timeout_ms);
	/* The SD stack leaves the stop command of CMD18 and CMD25 to the host. */
	if (sdhc_dwcmshc_is_open_ended(cmd)) {
		mode |= SDHC_REG_TRANSFER_MODE_MULTI_BLK_SEL | SDHC_REG_TRANSFER_MODE_AUTO_CMD12;
	} else if (data->blocks > 1U) {
		mode |= SDHC_REG_TRANSFER_MODE_MULTI_BLK_SEL;
	} else {
		/* Single-block transfer leaves MULTI_BLK_SEL cleared. */
	}

	if (is_read) {
		mode |= SDHC_REG_TRANSFER_MODE_DTD_READ;
	}

	if ((host->flags & DWCMSHC_HOST_USE_ADMA2) != 0U) {
		int ret = sdhc_dwcmshc_prepare_adma(dev, data, len);

		if (ret == 0) {
			uint8_t ctrl = sdhc_standard_read8(dev, SDHC_REG_HOST_CTRL1);

			use_adma = true;
			ctrl &= (uint8_t)~SDHC_REG_HOST_CTRL1_DMA_SEL_MASK;
			ctrl |= SDHC_REG_HOST_CTRL1_DMA_SEL_ADMA2_32;
			sdhc_standard_write8(dev, SDHC_REG_HOST_CTRL1, ctrl);
			sdhc_standard_write32(dev, SDHC_REG_ADMA_SYS_ADDR,
					      (uint32_t)(uintptr_t)host->adma_desc);
			mode |= SDHC_REG_TRANSFER_MODE_DMA_EN;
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

	sdhc_standard_write16(
		dev, SDHC_REG_BLOCK_SIZE,
		SDHC_REG_BLOCK_SIZE_MAKE(SDHC_REG_BLOCK_SIZE_SDMA_BDARY_512K, data->block_size));
	sdhc_standard_write16(dev, SDHC_REG_BLOCK_COUNT, (uint16_t)data->blocks);
	*xfer_mode = mode;

	return use_adma;
}

static int sdhc_dwcmshc_transfer_data(const struct device *dev, struct sdhc_data *sd_data,
				      bool is_read, bool use_adma, uint32_t *status)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint32_t ready = is_read ? SDHC_REG_INT_BUF_READ_READY : SDHC_REG_INT_BUF_WRITE_READY;
	uint32_t present =
		is_read ? SDHC_REG_PRESENT_STATE_BUF_READ_EN : SDHC_REG_PRESENT_STATE_BUF_WRITE_EN;
	k_timepoint_t deadline = sys_timepoint_calc(
		sdhc_dwcmshc_request_timeout(sd_data->timeout_ms, DWCMSHC_XFER_TIMEOUT_US));
	uint32_t block = 0U;
	int ret = 0;

	/* PIO moves a block each time the buffer holds one, or has room for one. */
	while (!use_adma && (block < sd_data->blocks)) {
		k_event_clear(&host->irq_event, ready);
		if ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) & present) != 0U) {
			sdhc_dwcmshc_transfer_pio(dev, sd_data, is_read, block);
			block++;
			continue;
		}
		ret = sdhc_dwcmshc_wait_event(host, ready, sys_timepoint_timeout(deadline), status);
		if (ret != 0) {
			break;
		}
	}

	if (ret == 0) {
		ret = sdhc_dwcmshc_wait_event(host, SDHC_REG_INT_XFER_COMPLETE,
					      sys_timepoint_timeout(deadline), status);
	}
	if (ret == 0) {
		return 0;
	}

	if ((*status & SDHC_REG_INT_ERROR) != 0U) {
		LOG_ERR("transfer error status 0x%08x adma 0x%02x", *status,
			sdhc_standard_read8(dev, SDHC_REG_ADMA_ERR_STAT));
	} else {
		LOG_ERR("data transfer timeout: %s blocks=%u/%u blksz=%u engine=%s",
			is_read ? "read" : "write", use_adma ? sd_data->blocks : block,
			sd_data->blocks, sd_data->block_size, use_adma ? "ADMA2" : "PIO");
	}

	return ret;
}

static int sdhc_dwcmshc_wait_inhibit(const struct device *dev, const struct sdhc_command *cmd,
				     const struct sdhc_data *data)
{
	uint32_t mask = SDHC_REG_PRESENT_STATE_CMD_INHIBIT;
	int ret;

	if (data != NULL) {
		mask |= SDHC_REG_PRESENT_STATE_DAT_INHIBIT;
	}

	/* A stop command must be issued while the current data transfer still owns DAT. */
	if (cmd->opcode == SD_STOP_TRANSMISSION) {
		mask &= ~SDHC_REG_PRESENT_STATE_DAT_INHIBIT;
	}

	ret = sdhc_dwcmshc_wait_inhibit_clear(
		dev, mask,
		sdhc_dwcmshc_request_timeout(cmd->timeout_ms, DWCMSHC_CMD_INHIBIT_TIMEOUT_US));
	if (ret != 0) {
		LOG_WRN("CMD%u inhibit wait timed out: mask=0x%08x present=0x%08x", cmd->opcode,
			mask, sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE));
	}

	return ret;
}

/*
 * Wait for an R1b command's busy period to finish. TOUT_CTRL_R is programmed before
 * the command so the hardware raises DATA_TIMEOUT on a busy timeout; the k_event_wait
 * timeout acts as a fallback if Transfer Complete is not delivered.
 */
static int sdhc_dwcmshc_wait_busy(const struct device *dev, int32_t timeout_ms, uint32_t *status)
{
	int ret = sdhc_dwcmshc_wait_event(
		sdhc_dwcmshc_get_host(dev), SDHC_REG_INT_XFER_COMPLETE,
		sdhc_dwcmshc_request_timeout(timeout_ms, DWCMSHC_READ_STATUS_TIMEOUT_US), status);

	if ((ret == -ETIMEDOUT) && ((*status & SDHC_REG_INT_ERROR) == 0U)) {
		uint32_t present = sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE);

		/* Without Transfer Complete, a released DAT0 still ends the busy period. */
		if (((present & SDHC_REG_PRESENT_STATE_DAT_INHIBIT) == 0U) &&
		    ((present & SDHC_REG_PRESENT_STATE_DAT0_LEVEL) != 0U)) {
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
		cmd->opcode, status, sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE),
		sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL),
		sdhc_standard_read8(dev, SDHC_REG_POWER_CTRL),
		sdhc_standard_read8(dev, SDHC_REG_HOST_CTRL1),
		sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2),
		sdhc_standard_read8(dev, SDHC_REG_ADMA_ERR_STAT));
	LOG_ERR("CMD%u command regs: arg=0x%08x cmd=0x%04x resp0=0x%08x int_en=0x%08x "
		"sig_en=0x%08x timeout=0x%02x",
		cmd->opcode, sdhc_standard_read32(dev, SDHC_REG_ARGUMENT1),
		sdhc_standard_read16(dev, SDHC_REG_COMMAND),
		sdhc_standard_read32(dev, SDHC_REG_RESPONSE_0_1),
		sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_STAT_EN),
		sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_SIG_EN),
		sdhc_standard_read8(dev, SDHC_REG_TIMEOUT_CTRL));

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
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	bool is_tuning = sdhc_dwcmshc_is_tuning_cmd(cmd->opcode);
	bool is_read = (data != NULL) && sdhc_dwcmshc_is_read_cmd(cmd);
	bool is_busy = (cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) == SD_RSP_TYPE_R1b;
	bool use_adma = false;
	size_t data_len = (data != NULL) ? ((size_t)data->block_size * (size_t)data->blocks) : 0U;
	uint32_t int_mask = SDHC_REG_INT_CMD_COMPLETE;
	uint32_t status = 0U;
	uint16_t mode = 0U;
	uint16_t flags;
	uint16_t cmd_reg;
	int ret;

	/* Wait until the command path, and the data path when used, can accept a request. */
	ret = sdhc_dwcmshc_wait_inhibit(dev, cmd, data);
	if (ret != 0) {
		goto error;
	}
	/* Discard status left by the previous request before programming this one. */
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT, SDHC_REG_INT_ALL_MASK);
	k_event_clear(&host->irq_event, SDHC_REG_INT_ALL_MASK);

	/* Program the data path first; non-data commands leave transfer mode cleared. */
	if (data != NULL) {
		use_adma = sdhc_dwcmshc_setup_data(dev, cmd, data, is_read, data_len, &mode);
	} else if (is_tuning) {
		mode = SDHC_REG_TRANSFER_MODE_DTD_READ;
		int_mask = SDHC_REG_INT_BUF_READ_READY;
	} else if (is_busy) {
		/* Busy responses use the data timeout counter even without a data payload. */
		sdhc_dwcmshc_set_data_timeout(dev, cmd->timeout_ms);
	} else {
		/* Non-data, non-busy commands keep mode cleared to 0. */
	}

	/* A tuning command needs the DATA bit despite having no software data buffer. */
	flags = sdhc_dwcmshc_cmd_flags(cmd, (data != NULL) || is_tuning);
	cmd_reg = SDHC_REG_COMMAND_MAKE(cmd->opcode, flags);

	LOG_DBG("CMD%u send: arg=0x%08x rsp=%s flags=0x%02x timeout=%d ms", cmd->opcode, cmd->arg,
		sdhc_dwcmshc_response_name(cmd->response_type), flags, cmd->timeout_ms);
	if (data != NULL) {
		LOG_DBG("CMD%u data: %s blocks=%u blksz=%u bytes=%zu engine=%s mode=0x%04x "
			"timeout=%d ms",
			cmd->opcode, is_read ? "read" : "write", data->blocks, data->block_size,
			data_len, use_adma ? "ADMA2" : "PIO", mode, data->timeout_ms);
	} else if (is_tuning) {
		LOG_DBG("CMD%u data: tuning blksz=%u mode=0x%04x", cmd->opcode,
			sdhc_standard_read16(dev, SDHC_REG_BLOCK_SIZE) &
				SDHC_REG_BLOCK_SIZE_XFER_MASK,
			mode);
	} else {
		/* No data payload to trace. */
	}

	/*
	 * Write TRANSFER_MODE (low 16 bits) and COMMAND (high 16 bits) together in one
	 * 32-bit transaction so non-data commands always clear prior mode bits and 32-bit
	 * RMW accessors never re-trigger an earlier COMMAND write.
	 */
	sdhc_standard_write32(dev, SDHC_REG_ARGUMENT1, cmd->arg);
	sdhc_standard_write32(dev, SDHC_REG_TRANSFER_MODE, ((uint32_t)cmd_reg << 16U) | mode);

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
			sdhc_dwcmshc_request_timeout(cmd->timeout_ms,
						     DWCMSHC_READ_STATUS_TIMEOUT_US),
			&status);
		if (ret != 0) {
			goto error;
		}
	}

	if ((cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) != SD_RSP_TYPE_NONE) {
		sdhc_dwcmshc_cmd_done(dev, cmd);
	}

	if ((cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) == SD_RSP_TYPE_R2) {
		LOG_DBG("CMD%u done: rsp=%08x:%08x:%08x:%08x cmd_status=0x%08x present=0x%08x",
			cmd->opcode, cmd->response[3], cmd->response[2], cmd->response[1],
			cmd->response[0], status,
			sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE));
	} else {
		LOG_DBG("CMD%u done: rsp=0x%08x cmd_status=0x%08x present=0x%08x", cmd->opcode,
			cmd->response[0], status,
			sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE));
	}

	if (is_busy && (data == NULL)) {
		ret = sdhc_dwcmshc_wait_busy(dev, cmd->timeout_ms, &status);
		if (ret != 0) {
			goto error;
		}
		LOG_DBG("CMD%u busy released: present=0x%08x", cmd->opcode,
			sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE));
	}

	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT, SDHC_REG_INT_ALL_MASK);
	return 0;

error:
	/* Preserve diagnostics before clearing status and resetting the affected state machines. */
	sdhc_dwcmshc_log_request_error(dev, cmd, data, is_read, is_tuning, ret, status);
	sdhc_standard_write32(dev, SDHC_REG_NORMAL_INT_STAT, SDHC_REG_INT_ALL_MASK);
	(void)sdhc_dwcmshc_reset_mask(dev, SDHC_REG_SW_RESET_CMD);
	if ((data != NULL) || is_tuning || is_busy) {
		(void)sdhc_dwcmshc_reset_mask(dev, SDHC_REG_SW_RESET_DAT);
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
		    (data->block_size > SDHC_STANDARD_MAX_BLOCK_SIZE) || (data->blocks == 0U) ||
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
				.timeout_ms = DWCMSHC_STOP_TIMEOUT_MS,
			};

			(void)sdhc_dwcmshc_do_request(dev, &stop, NULL);
		}
	}

	k_mutex_unlock(&host->lock);

	return ret;
}

static int sdhc_dwcmshc_apply_io(const struct device *dev, struct sdhc_io *ios)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	const struct sdhc_common_config *common = &config->standard.common;
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	struct sdhc_io previous_io = host->ios;
	uint32_t target_clock;
	uint8_t pwr = 0U;
	uint8_t ctrl;
	uint16_t ctrl2;
	uint16_t clk;
	int ret;

	if ((ios->clock != 0U) &&
	    ((ios->clock > common->max_bus_freq) || (ios->clock < common->min_bus_freq))) {
		LOG_ERR("clock %u outside supported range [%u, %u]", ios->clock,
			common->min_bus_freq, common->max_bus_freq);
		return -EINVAL;
	}

	LOG_DBG("clock %u->%u timing %s->%s width %u->%u", previous_io.clock, ios->clock,
		sdhc_timing_mode_str(previous_io.timing), sdhc_timing_mode_str(ios->timing),
		previous_io.bus_width, ios->bus_width);
	LOG_DBG("voltage %s->%s power %s->%s", sd_voltage_str(previous_io.signal_voltage),
		sd_voltage_str(ios->signal_voltage),
		sdhc_dwcmshc_power_name(previous_io.power_mode),
		sdhc_dwcmshc_power_name(ios->power_mode));

	/* Select the voltage encoding for the SDHCI power control register. */
	if (ios->signal_voltage == SD_VOL_1_8_V) {
		pwr = SDHC_REG_POWER_CTRL_VOLT_180;
	} else if (ios->signal_voltage == SD_VOL_3_0_V) {
		pwr = SDHC_REG_POWER_CTRL_VOLT_300;
	} else {
		pwr = SDHC_REG_POWER_CTRL_VOLT_330;
	}

	/*
	 * Reset the controller on power-off so no prior timing, tuning, or strobe
	 * configuration persists across a card power cycle.
	 */
	if (ios->power_mode == SDHC_POWER_OFF) {
		host->flags &= ~DWCMSHC_HOST_INIT_CLOCKS;
		ret = sdhc_dwcmshc_reset_all_locked(dev);
		if (ret != 0) {
			return ret;
		}
	}

	/* Apply bus power before enabling the card clock; power off keeps the clock stopped. */
	if (ios->power_mode == SDHC_POWER_OFF) {
		sdhc_standard_write8(dev, SDHC_REG_POWER_CTRL, 0U);
		target_clock = 0U;
	} else {
		if (previous_io.power_mode != SDHC_POWER_ON) {
			host->flags |= DWCMSHC_HOST_INIT_CLOCKS;
		}
		sdhc_standard_write8(dev, SDHC_REG_POWER_CTRL,
				     pwr | SDHC_REG_POWER_CTRL_BUS_POWER);
		target_clock = ios->clock;
	}

	/* Make the requested timing available while the platform configures its clock. */
	host->ios = *ios;
	if (target_clock != host->clock_hz) {
		ret = sdhc_dwcmshc_set_clock(dev, target_clock);
		if (ret != 0) {
			LOG_ERR("set_io clock change %u->%u failed: %d", previous_io.clock,
				target_clock, ret);
			host->ios = previous_io;
			return ret;
		}
	}

	/*
	 * After bus power transitions on and the card clock starts, wait at least
	 * 74 clock cycles so the card completes power-on initialization before CMD0.
	 */
	if (((host->flags & DWCMSHC_HOST_INIT_CLOCKS) != 0U) && (target_clock > 0U)) {
		uint32_t delay_us =
			MAX(DIV_ROUND_UP(DWCMSHC_INIT_CLOCK_CYCLES * USEC_PER_SEC, target_clock),
			    DWCMSHC_MIN_INIT_DELAY_US);

		k_usleep(delay_us);
		host->flags &= ~DWCMSHC_HOST_INIT_CLOCKS;
	}

	/* Set the data bus width. */
	ctrl = sdhc_standard_read8(dev, SDHC_REG_HOST_CTRL1);
	if (ios->bus_width == SDHC_BUS_WIDTH8BIT) {
		ctrl &= (uint8_t)~SDHC_REG_HOST_CTRL1_4BIT_BUS;
		ctrl |= SDHC_REG_HOST_CTRL1_8BIT_BUS;
	} else {
		ctrl &= (uint8_t)~SDHC_REG_HOST_CTRL1_8BIT_BUS;
		if (ios->bus_width == SDHC_BUS_WIDTH4BIT) {
			ctrl |= SDHC_REG_HOST_CTRL1_4BIT_BUS;
		} else {
			ctrl &= (uint8_t)~SDHC_REG_HOST_CTRL1_4BIT_BUS;
		}
	}

	/* Enable the SDHCI high-speed mode for every non-legacy timing. */
	if (ios->timing != SDHC_TIMING_LEGACY) {
		ctrl |= SDHC_REG_HOST_CTRL1_HIGH_SPEED;
	} else {
		ctrl &= (uint8_t)~SDHC_REG_HOST_CTRL1_HIGH_SPEED;
	}
	sdhc_standard_write8(dev, SDHC_REG_HOST_CTRL1, ctrl);

	/* Select the UHS-I or MMC signaling mode and 1.8V signaling state. */
	ctrl2 = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	ctrl2 &= (uint16_t)~(SDHC_REG_HOST_CTRL2_UHS_MASK | SDHC_REG_HOST_CTRL2_18V_SIG_EN);
	if (ios->signal_voltage == SD_VOL_1_8_V) {
		ctrl2 |= SDHC_REG_HOST_CTRL2_18V_SIG_EN;
	}
	switch (ios->timing) {
	case SDHC_TIMING_HS400:
		ctrl2 |= DWCMSHC_CTRL_UHS_HS400;
		break;
	case SDHC_TIMING_HS200:
	case SDHC_TIMING_SDR104:
		ctrl2 |= SDHC_REG_HOST_CTRL2_UHS_SDR104;
		break;
	case SDHC_TIMING_SDR50:
		ctrl2 |= SDHC_REG_HOST_CTRL2_UHS_SDR50;
		break;
	case SDHC_TIMING_DDR50:
	case SDHC_TIMING_DDR52:
		ctrl2 |= SDHC_REG_HOST_CTRL2_UHS_DDR50;
		break;
	case SDHC_TIMING_HS:
	case SDHC_TIMING_SDR25:
		ctrl2 |= SDHC_REG_HOST_CTRL2_UHS_SDR25;
		break;
	default:
		ctrl2 |= SDHC_REG_HOST_CTRL2_UHS_SDR12;
		break;
	}

	/* Gate the card clock while updating HOST_CTRL2 speed mode bits. */
	clk = sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL);
	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL,
			      clk & (uint16_t)~SDHC_REG_CLOCK_CTRL_SD_CLK_EN);
	sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, ctrl2);
	sdhc_standard_write16(dev, SDHC_REG_CLOCK_CTRL, clk);

	/* Apply SoC-specific settings after the common host controls are programmed. */
	if ((config->ops != NULL) && (config->ops->set_ios_post != NULL)) {
		ret = config->ops->set_ios_post(dev, ios);
		if (ret != 0) {
			return ret;
		}
	}
	LOG_DBG("done: clock=%u timing=%s width=%u voltage=%s power=%s", host->clock_hz,
		sdhc_timing_mode_str(host->ios.timing), host->ios.bus_width,
		sd_voltage_str(host->ios.signal_voltage),
		sdhc_dwcmshc_power_name(host->ios.power_mode));
	LOG_DBG("regs: clk=0x%04x pwr=0x%02x hc=0x%02x hc2=0x%04x",
		sdhc_standard_read16(dev, SDHC_REG_CLOCK_CTRL),
		sdhc_standard_read8(dev, SDHC_REG_POWER_CTRL),
		sdhc_standard_read8(dev, SDHC_REG_HOST_CTRL1),
		sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2));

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

	if (config->non_removable) {
		return 1;
	}

	if ((config->ops != NULL) && (config->ops->get_card_present != NULL)) {
		return config->ops->get_card_present(dev);
	}

	return ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) &
		 SDHC_REG_PRESENT_STATE_CARD_INSERTED) != 0U)
		       ? 1
		       : 0;
}

static int sdhc_dwcmshc_tune(const struct device *dev)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	uint32_t opcode;
	uint16_t blksz;
	uint16_t ctrl;
	int ret = -ETIMEDOUT;

	switch (host->ios.timing) {
	case SDHC_TIMING_HS200:
		opcode = MMC_SEND_TUNING_BLOCK;
		blksz = (host->ios.bus_width == SDHC_BUS_WIDTH8BIT) ? 128U : 64U;
		break;
	case SDHC_TIMING_SDR50:
	case SDHC_TIMING_SDR104:
	case SDHC_TIMING_DDR50:
		opcode = SD_SEND_TUNING_BLOCK;
		blksz = 64U;
		break;
	default:
		return -EINVAL;
	}

	ctrl = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	ctrl |= SDHC_REG_HOST_CTRL2_EXEC_TUNING;
	sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, ctrl);
	LOG_DBG("tuning start: CMD%u clock=%u timing=%s width=%u ctrl2=0x%04x", opcode,
		host->clock_hz, sdhc_timing_mode_str(host->ios.timing), host->ios.bus_width, ctrl);

	for (uint32_t i = 0U; i < DWCMSHC_TUNING_MAX_LOOPS; i++) {
		struct sdhc_command cmd = {
			.opcode = opcode,
			.arg = 0U,
			.response_type = SD_RSP_TYPE_R1,
			.timeout_ms = DWCMSHC_TUNING_TIMEOUT_MS,
		};

		sdhc_standard_write16(
			dev, SDHC_REG_BLOCK_SIZE,
			SDHC_REG_BLOCK_SIZE_MAKE(SDHC_REG_BLOCK_SIZE_SDMA_BDARY_512K, blksz));

		ret = sdhc_dwcmshc_do_request(dev, &cmd, NULL);
		if (ret != 0) {
			break;
		}

		ret = -ETIMEDOUT;
		ctrl = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
		if ((ctrl & SDHC_REG_HOST_CTRL2_EXEC_TUNING) == 0U) {
			if ((ctrl & SDHC_REG_HOST_CTRL2_SAMP_CLK_SEL) != 0U) {
				LOG_DBG("tuning passed after %u attempts: ctrl2=0x%04x", i + 1U,
					ctrl);
				return 0;
			}
			break;
		}
	}

	/* Fall back to the fixed sampling clock when tuning does not converge. */
	ctrl = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL2);
	ctrl &= (uint16_t)~(SDHC_REG_HOST_CTRL2_EXEC_TUNING | SDHC_REG_HOST_CTRL2_SAMP_CLK_SEL);
	sdhc_standard_write16(dev, SDHC_REG_HOST_CTRL2, ctrl);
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
	return ((sdhc_standard_read32(dev, SDHC_REG_PRESENT_STATE) &
		 SDHC_REG_PRESENT_STATE_DAT0_LEVEL) == 0U)
		       ? 1
		       : 0;
}

int sdhc_dwcmshc_get_host_props(const struct device *dev, struct sdhc_host_props *props)
{
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);

	if (props == NULL) {
		return -EINVAL;
	}

	*props = host->standard.props;

	return 0;
}

int sdhc_dwcmshc_init(const struct device *dev)
{
	const struct sdhc_dwcmshc_host_config *config = sdhc_dwcmshc_get_config(dev);
	const struct sdhc_common_config *common = &config->standard.common;
	struct sdhc_dwcmshc_host *host = sdhc_dwcmshc_get_host(dev);
	struct sdhc_host_props *props = &host->standard.props;
	uint8_t power = 0U;
	int ret;

	DEVICE_MMIO_NAMED_MAP(dev, sdhc_base, K_MEM_CACHE_NONE | K_MEM_DIRECT_MAP);
	k_event_init(&host->irq_event);
	k_mutex_init(&host->lock);

	if ((config->ops != NULL) && (config->ops->init != NULL)) {
		ret = config->ops->init(dev);
		if (ret != 0) {
			return ret;
		}
	}

	sdhc_common_dt_props_init(props, common);
	sdhc_standard_capabilities_init(dev);

	host->version = sdhc_standard_read16(dev, SDHC_REG_HOST_CTRL_VER);
	if (host->max_clk == 0U) {
		host->max_clk = props->host_caps.sd_base_clk * 1000000U;
	}
	if (host->max_clk == 0U) {
		host->max_clk = common->max_bus_freq;
	}
	if ((host->version & SDHC_REG_HOST_CTRL_VER_SPEC_MASK) >=
	    SDHC_REG_HOST_CTRL_VER_SPEC_300) {
		host->clk_mul = props->host_caps.clk_multiplier;
	}

	/* Restrict controller capabilities to what the board and driver support. */
	props->host_caps.bus_8_bit_support =
		((common->bus_width >= 8U) && (props->host_caps.bus_8_bit_support != 0U)) ? 1U : 0U;
	props->hs400_enhanced_strobe_support = common->mmc_hs400_enhanced_strobe &&
					       (config->ops != NULL) &&
					       (config->ops->set_ios_post != NULL);
	props->host_caps.sdma_support = 0U;
	if (common->mmc_hs200_1_8v || common->mmc_hs400_1_8v) {
		props->host_caps.vol_180_support = 1U;
	}
	props->host_caps.sd_base_clk = host->max_clk / 1000000U;

	LOG_DBG("host: version=0x%04x max_clk=%u clk_mul=%u", host->version, host->max_clk,
		host->clk_mul);

	ret = sdhc_dwcmshc_reset_all_locked(dev);
	if (ret != 0) {
		return ret;
	}
	sdhc_dwcmshc_select_transfer_mode(host);
	props->host_caps.adma_2_support = ((host->flags & DWCMSHC_HOST_USE_ADMA2) != 0U) ? 1U : 0U;

	if (props->host_caps.vol_330_support != 0U) {
		power = SDHC_REG_POWER_CTRL_VOLT_330;
	} else if (props->host_caps.vol_300_support != 0U) {
		power = SDHC_REG_POWER_CTRL_VOLT_300;
	} else if (props->host_caps.vol_180_support != 0U) {
		power = SDHC_REG_POWER_CTRL_VOLT_180;
	} else {
		power = 0U;
	}

	if (power != 0U) {
		power |= SDHC_REG_POWER_CTRL_BUS_POWER;
	}
	sdhc_standard_write8(dev, SDHC_REG_POWER_CTRL, power);
	if (config->irq_config_func != NULL) {
		config->irq_config_func(dev);
	}
	LOG_DBG("host initialized: power=0x%02x int_enable=0x%08x", power,
		sdhc_standard_read32(dev, SDHC_REG_NORMAL_INT_STAT_EN));

	return 0;
}
