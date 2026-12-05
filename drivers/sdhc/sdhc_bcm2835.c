/*
 * Copyright (c) 2026 Jonathan Elliot Peace <jep@alphabetiq.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Broadcom BCM283x Arasan SDHCI host controller. Standard SDHCI
 * register layout with three silicon quirks:
 *
 *   - All register accesses must be 32-bit aligned and 32-bit wide;
 *     sub-word accesses corrupt or hang the controller. SDHCI 16-bit
 *     fields are composed into the containing 32-bit word.
 *
 *   - The CAPABILITIES register at 0x40 reads as zero on this
 *     silicon. get_host_props() returns fixed values instead.
 *
 *   - There is no card-detect line, high speed comes from the clock
 *     divider alone, the data timeout counts SD clocks, and the preset
 *     values are unusable, so clock and voltage are set explicitly.
 *
 * IRQ-driven completion: CMD_COMPLETE / DATA_END are SIGNAL_ENABLE'd
 * and demuxed in the ISR; the request thread sleeps on cmd_done /
 * data_done sems. The Arasan's built-in DMA is not usable
 * (CAPABILITIES reads zero) so data bytes move through the BUFFER
 * FIFO via the external BCM2835 DMA engine, DREQ-handshaked. R1b/R5b
 * responses are not supported.
 */

#define DT_DRV_COMPAT brcm_bcm2835_sdhci

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/cache.h>
#include <zephyr/drivers/dma.h>
#if defined(CONFIG_ARM64)
#include <zephyr/arch/arm64/arm_mem.h>
#define BCM2835_SDHCI_MMIO_FLAGS  K_MEM_ARM_DEVICE_nGnRE
#else
/* AArch32 MMU driver does not expose the ARM64 device-memory subvariants;
 * K_MEM_CACHE_NONE maps to Device on ARMv6/v7-A, which is the correct
 * attribute for the BCM283x peripheral window.
 */
#define BCM2835_SDHCI_MMIO_FLAGS  K_MEM_CACHE_NONE
#endif
#include <zephyr/sd/sd_spec.h>
#include <string.h>

#include "sdhc_standard_core.h"

LOG_MODULE_REGISTER(sdhc_bcm2835, CONFIG_SDHC_LOG_LEVEL);

/* Optional state that takes the controller off pins it should not use.
 * It can be routed to more than one pin group at a time, and then reads
 * DAT1..3 from the wrong one.
 */
#define PINCTRL_STATE_RELEASE PINCTRL_STATE_PRIV_START

/* Register offsets come from sdhc_standard_core.h. This controller only
 * takes 32-bit accesses, so 16-bit registers are always reached through
 * the containing 32-bit word: BLOCK_SIZE carries BLOCK_COUNT in its high
 * half, TRANSFER_MODE carries COMMAND, HOST_CTRL1 carries POWER_CTRL,
 * CLOCK_CTRL carries TIMEOUT_CTRL and SW_RESET, and each NORMAL_INT
 * register carries its ERROR_INT counterpart.
 */

/* COMMAND shares a word with TRANSFER_MODE; writing it fires the command */
#define BCM2835_SDHCI_COMMAND(bits)	((uint32_t)(bits) << 16)

/* ERROR_INT shares a word with NORMAL_INT, in status and both enables */
#define BCM2835_SDHCI_ERROR_INT(bits)	((uint32_t)(bits) << 16)

#define BCM2835_SDHCI_CMD_ERRORS					\
	BCM2835_SDHCI_ERROR_INT(SDHC_ERROR_INT_STAT_CMD_TIMEOUT |	\
				SDHC_ERROR_INT_STAT_CMD_CRC |		\
				SDHC_ERROR_INT_STAT_CMD_END_BIT |	\
				SDHC_ERROR_INT_STAT_CMD_INDEX)
#define BCM2835_SDHCI_DATA_ERRORS					\
	BCM2835_SDHCI_ERROR_INT(SDHC_ERROR_INT_STAT_DATA_TIMEOUT |	\
				SDHC_ERROR_INT_STAT_DATA_CRC |		\
				SDHC_ERROR_INT_STAT_DATA_END_BIT)

/* POWER_CTRL shares a word with HOST_CTRL1 */
#define BCM2835_SDHCI_POWER_CTRL(bits)	((uint32_t)(bits) << 8)

/* TIMEOUT_CTRL and SW_RESET share a word with CLOCK_CTRL */
#define BCM2835_SDHCI_TIMEOUT_CTRL(val)	((uint32_t)(val) << 16)
#define BCM2835_SDHCI_SW_RESET(bits)	((uint32_t)(bits) << 24)

/* Software reset timeout. The reset bits self-clear in microseconds on
 * healthy silicon, so 100 ms is a generous ceiling. Same for
 * clock-stable.
 */
#define BCM2835_SDHCI_RESET_TIMEOUT_US	100000
#define BCM2835_SDHCI_CLK_STABLE_US	100000

/* Largest block: 1024 does not fit the 10-bit block size field */
#define BCM2835_MAX_BLOCK_BYTES		512

struct sdhc_bcm2835_config {
	DEVICE_MMIO_ROM;
	const struct pinctrl_dev_config *pincfg;
	const struct device *dma_dev;
	uint32_t clock_freq;
	uint32_t min_bus_freq;
	uint32_t max_bus_freq;
	uint32_t fifo_phys;	/* ARM-phys addr of SDHCI BUFFER (base + 0x20) */
	uint32_t dma_dreq;	/* DREQ slot programmed into the DMA channel */
	uint8_t bus_width;
	void (*irq_config_func)(void);
};

struct sdhc_bcm2835_data {
	DEVICE_MMIO_RAM;
	struct sdhc_io host_io;
	/* External DMA engine state. One channel acquired at init and
	 * reconfigured per-transfer for direction; only one transfer is
	 * ever in flight on this controller so no per-direction split.
	 */
	uint32_t dma_channel;
	struct k_sem dma_done;
	int dma_status;		/* set by callback; 0 = success */
	struct dma_block_config dma_block;
	struct dma_config dma_cfg;

	/* IRQ-driven CMD/DATA completion. The ISR captures INT_STATUS
	 * bits matching cmd_mask / data_mask, ACKs them by W1C, and
	 * gives the sem. Only one command/transfer is ever in flight, so
	 * a single state slot is enough.
	 */
	struct k_sem cmd_done;
	struct k_sem data_done;
	uint32_t cmd_status;	/* captured INT_STATUS bits (success + errors) */
	uint32_t data_status;

	/* SDIO in-band interrupt callback (set via .enable_interrupt).
	 * The card asserts DAT1 (CARD_INT) to wake the SDIO consumer.
	 */
	sdhc_interrupt_cb_t sdhc_cb;
	void *sdhc_cb_user_data;
};

/* Forward decl: error recovery in request() needs to reset the cmd line. */
static int sdhc_bcm2835_soft_reset(const struct device *dev, uint32_t mask);

/* Forward decl: the per-instance IRQ setup references it; body is below
 * (alongside the .enable_interrupt / .disable_interrupt implementations).
 */
static void sdhc_bcm2835_isr(const struct device *dev);

/* Default command timeout when the caller leaves cmd->timeout_ms zero. A
 * backstop: the controller normally raises its own command timeout first.
 */
#define BCM2835_SDHCI_CMD_TIMEOUT_MS	5000

/* Build the full 32-bit CMDTM word -- TRANSFER_MODE in the low 16 bits,
 * COMMAND in the high 16. Writing this 32-bit word fires the command;
 * the BCM 32-bit-only access requirement makes the natural composition
 * here (write the whole word in one go) the right thing.
 *
 * We deliberately don't support R1b yet: the controller waits for DAT0
 * to clear after a busy response, which can hang indefinitely if the
 * card never deasserts busy. SDIO data traffic (CMD53) uses R5, not
 * R5b -- so R1b isn't on the hot path.
 */
static int sdhc_bcm2835_build_cmd(const struct sdhc_command *cmd,
				  const struct sdhc_data *data, uint32_t *cmdtm)
{
	uint32_t command = cmd->opcode << SDHC_COMMAND_OPCODE_SHIFT;
	uint32_t mode = 0;
	uint32_t rsp = cmd->response_type & SDHC_NATIVE_RESPONSE_MASK;

	if (data != NULL) {
		command |= SDHC_COMMAND_DATA;
		/* TRANSFER_MODE bits (low 16): block-count enable, direction,
		 * multi-block if blocks > 1. AUTO_CMD12 / AUTO_CMD23 are not
		 * used -- SDIO CMD53 carries its own byte/block count and the
		 * card terminates without needing CMD12.
		 *
		 * Direction inference: Zephyr's sdhc_data has no explicit
		 * direction field. For canonical SD opcodes the direction is
		 * baked into the opcode; for SDIO CMD53 it's in arg bit 31
		 * per the SDIO spec (1=write, 0=read).
		 */
		bool is_read;

		switch (cmd->opcode) {
		case SDIO_RW_EXTENDED:
			is_read = !(cmd->arg & BIT(SDIO_CMD_ARG_RW_SHIFT));
			break;
		case SD_READ_SINGLE_BLOCK:
		case SD_READ_MULTIPLE_BLOCK:
		case SD_APP_SEND_SCR:
		case SD_APP_SEND_STATUS:
		case SD_APP_SEND_NUM_WRITTEN_BLK:
		case SD_SWITCH:
			is_read = true;
			break;
		case SD_WRITE_SINGLE_BLOCK:
		case SD_WRITE_MULTIPLE_BLOCK:
			is_read = false;
			break;
		default:
			/* Other opcodes shouldn't carry a data phase. Refuse
			 * rather than silently picking a direction.
			 */
			return -EINVAL;
		}

		mode |= SDHC_TRANSFER_MODE_COUNT;
		if (is_read) {
			mode |= SDHC_TRANSFER_MODE_READ;
		}
		if (data->blocks > 1) {
			mode |= SDHC_TRANSFER_MODE_MULTI;
		}
	}

	switch (rsp) {
	case SD_RSP_TYPE_NONE:
		/* SDHC_COMMAND_RSP_NONE is zero */
		break;
	case SD_RSP_TYPE_R2:
		command |= SDHC_COMMAND_RSP_136 | SDHC_COMMAND_CRC;
		break;
	case SD_RSP_TYPE_R3:
	case SD_RSP_TYPE_R4:
		/* OCR / IO_SEND_OP_COND -- no CRC check, no index check */
		command |= SDHC_COMMAND_RSP_48;
		break;
	case SD_RSP_TYPE_R1:
	case SD_RSP_TYPE_R5:
	case SD_RSP_TYPE_R6:
	case SD_RSP_TYPE_R7:
		command |= SDHC_COMMAND_RSP_48 | SDHC_COMMAND_CRC |
			   SDHC_COMMAND_INDEX;
		break;
	case SD_RSP_TYPE_R1b:
	case SD_RSP_TYPE_R5b:
		/* TODO: R1b/R5b need busy-wait on DAT0; not handled yet. */
		return -ENOTSUP;
	default:
		return -EINVAL;
	}

	*cmdtm = BCM2835_SDHCI_COMMAND(command) | mode;
	return 0;
}

/* External DMA completion. The Zephyr DMA core invokes this from an ISR
 * context after the BCM2835 DMA engine raises its per-channel done bit.
 * Just stash status + wake the request thread; the SDHCI side has its
 * own DATA_END to wait on separately.
 */
static void sdhc_bcm2835_dma_cb(const struct device *dma_dev, void *user_data,
				uint32_t channel, int status)
{
	struct sdhc_bcm2835_data *drvdata = user_data;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);
	drvdata->dma_status = status;
	k_sem_give(&drvdata->dma_done);
}

/* Arm the external DMA engine to drain (RX) or fill (TX) the SDHCI
 * BUFFER FIFO. Must be called BEFORE the command is fired -- otherwise
 * the controller's FIFO can fill on a multi-KB read while DMA is still
 * being configured, stalling the data phase or worse losing data.
 *
 * The controller itself is NOT told it's doing DMA (TRANSFER_MODE.DMA_EN
 * stays zero); from its perspective the FIFO is accessed via the BUFFER
 * port as in PIO. The external engine just steals every FIFO access via
 * the DREQ handshake, freeing the CPU to do other work.
 *
 * Cache management on the user buffer:
 *   TX: flush -- write back any CPU-dirty cache lines so the engine
 *       reads the latest data from DRAM.
 *   RX: invalidate -- drop any speculatively-loaded stale lines so the
 *       engine's DRAM writes are not masked when the CPU re-reads.
 * A second invalidate-after on RX lives in transfer_data().
 *
 * Requires CONFIG_CACHE_MANAGEMENT=y (Kconfig.bcm2835 selects it).
 */
static int sdhc_bcm2835_dma_prepare(const struct device *dev,
				    struct sdhc_data *data, bool is_read)
{
	const struct sdhc_bcm2835_config *cfg = dev->config;
	struct sdhc_bcm2835_data *drvdata = dev->data;
	size_t total = (size_t)data->blocks * data->block_size;
	int ret;

	if (is_read) {
		sys_cache_data_invd_range(data->data, total);
	} else {
		sys_cache_data_flush_range(data->data, total);
	}

	memset(&drvdata->dma_block, 0, sizeof(drvdata->dma_block));
	memset(&drvdata->dma_cfg, 0, sizeof(drvdata->dma_cfg));

	if (is_read) {
		drvdata->dma_block.source_address = cfg->fifo_phys;
		drvdata->dma_block.dest_address   = (uint32_t)(uintptr_t)data->data;
		drvdata->dma_block.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		drvdata->dma_block.dest_addr_adj   = DMA_ADDR_ADJ_INCREMENT;
		drvdata->dma_cfg.channel_direction = PERIPHERAL_TO_MEMORY;
	} else {
		drvdata->dma_block.source_address = (uint32_t)(uintptr_t)data->data;
		drvdata->dma_block.dest_address   = cfg->fifo_phys;
		drvdata->dma_block.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		drvdata->dma_block.dest_addr_adj   = DMA_ADDR_ADJ_NO_CHANGE;
		drvdata->dma_cfg.channel_direction = MEMORY_TO_PERIPHERAL;
	}
	drvdata->dma_block.block_size = total;

	drvdata->dma_cfg.dma_slot             = cfg->dma_dreq;
	drvdata->dma_cfg.complete_callback_en = 1;
	drvdata->dma_cfg.block_count          = 1;
	drvdata->dma_cfg.head_block           = &drvdata->dma_block;
	drvdata->dma_cfg.dma_callback         = sdhc_bcm2835_dma_cb;
	drvdata->dma_cfg.user_data            = drvdata;
	/* One 32-bit word per DREQ — matches the SDHCI BUFFER access width. */
	drvdata->dma_cfg.source_data_size     = 4;
	drvdata->dma_cfg.dest_data_size       = 4;
	drvdata->dma_cfg.source_burst_length  = 4;
	drvdata->dma_cfg.dest_burst_length    = 4;

	k_sem_reset(&drvdata->dma_done);
	drvdata->dma_status = 0;

	ret = dma_config(cfg->dma_dev, drvdata->dma_channel, &drvdata->dma_cfg);
	if (ret != 0) {
		LOG_ERR("dma_config failed: %d", ret);
		return ret;
	}
	ret = dma_start(cfg->dma_dev, drvdata->dma_channel);
	if (ret != 0) {
		LOG_ERR("dma_start failed: %d", ret);
		return ret;
	}
	return 0;
}

/* Abandon a data phase that won't complete. The DMA channel is stopped
 * first: a channel still running can move FIFO words after the data line
 * reset, and the DMA driver refuses to configure it again (-EBUSY), so
 * every later data command would fail.
 */
static void sdhc_bcm2835_abort_data(const struct device *dev)
{
	const struct sdhc_bcm2835_config *cfg = dev->config;
	struct sdhc_bcm2835_data *drvdata = dev->data;

	dma_stop(cfg->dma_dev, drvdata->dma_channel);
	(void)sdhc_bcm2835_soft_reset(dev, SDHC_SW_RESET_DATA);
}

/* Wait for the data phase to finish on both sides: the SDHCI controller
 * raises DATA_END once it has moved every byte across the FIFO; the DMA
 * engine raises its completion callback once it has flushed the last
 * burst into DRAM (for RX) or read the last burst from DRAM (for TX).
 * Both must happen; either-order works in practice but we wait DATA_END
 * first because it carries the controller-side error bits.
 *
 * Post-DMA invalidate on RX guards against any speculative line-fill
 * the CPU may have done into cache while DMA was in flight.
 */
static int sdhc_bcm2835_transfer_data(const struct device *dev,
				      struct sdhc_data *data, bool is_read,
				      int timeout_ms)
{
	const struct sdhc_bcm2835_config *cfg = dev->config;
	struct sdhc_bcm2835_data *drvdata = dev->data;
	uintptr_t base = DEVICE_MMIO_GET(dev);
	size_t total = (size_t)data->blocks * data->block_size;
	uint32_t int_status;

	if (k_sem_take(&drvdata->data_done, SYS_TIMEOUT_MS(timeout_ms)) != 0) {
		LOG_ERR("data %s: DATA_END timeout (pstate=0x%08x)",
			is_read ? "read" : "write",
			sys_read32(base + SDHC_REG_PRESENT_STATE));
		dma_stop(cfg->dma_dev, drvdata->dma_channel);
		/* The controller is still mid-transfer, with the DAT lines
		 * inhibited: without a reset every later data command fails
		 * too, even after the card's transfer is aborted.
		 */
		(void)sdhc_bcm2835_soft_reset(dev, SDHC_SW_RESET_CMD |
						   SDHC_SW_RESET_DATA);
		return -ETIMEDOUT;
	}
	int_status = drvdata->data_status;
	if (int_status & BCM2835_SDHCI_DATA_ERRORS) {
		LOG_ERR("data %s end: int_status=0x%08x (pstate=0x%08x)",
			is_read ? "read" : "write", int_status,
			sys_read32(base + SDHC_REG_PRESENT_STATE));
		sdhc_bcm2835_abort_data(dev);
		return -EIO;
	}

	/* DMA-side completion. DATA_END fires when the SDHCI moves the last
	 * byte across the FIFO; the DMA engine has at most one burst still
	 * to flush. 100 ms is several orders of magnitude over worst-case.
	 */
	if (k_sem_take(&drvdata->dma_done, K_MSEC(100)) != 0) {
		LOG_ERR("data %s: DMA callback timeout after DATA_END",
			is_read ? "read" : "write");
		sdhc_bcm2835_abort_data(dev);
		return -EIO;
	}
	if (drvdata->dma_status != 0) {
		LOG_ERR("data %s: DMA callback status %d",
			is_read ? "read" : "write", drvdata->dma_status);
		sdhc_bcm2835_abort_data(dev);
		return -EIO;
	}

	if (is_read) {
		sys_cache_data_invd_range(data->data, total);
	}

	data->bytes_xfered = total;
	return 0;
}

/* Copy the response register(s) into cmd->response[]. The controller
 * strips the CRC byte from a long (R2) response, so it is shifted up by 8
 * bits to the layout the SD stack decodes. Other responses use one word.
 */
static void sdhc_bcm2835_read_response(const struct device *dev,
				       struct sdhc_command *cmd)
{
	uintptr_t base = DEVICE_MMIO_GET(dev);
	uint32_t prev = 0;

	if ((cmd->response_type & SDHC_NATIVE_RESPONSE_MASK) != SD_RSP_TYPE_R2) {
		cmd->response[0] = sys_read32(base + SDHC_REG_RESPONSE_0_1);
		return;
	}

	for (size_t i = 0; i < ARRAY_SIZE(cmd->response); i++) {
		uint32_t word = sys_read32(base + SDHC_REG_RESPONSE_0_1 + 4U * i);

		cmd->response[i] = (word << 8) | (prev >> 24);
		prev = word;
	}
}

static int sdhc_bcm2835_request(const struct device *dev,
				struct sdhc_command *cmd,
				struct sdhc_data *data)
{
	uintptr_t base = DEVICE_MMIO_GET(dev);
	struct sdhc_bcm2835_data *drvdata = dev->data;
	uint32_t cmdtm;
	uint32_t int_status;
	int cmd_timeout_ms;
	int data_timeout_ms;
	bool is_read;
	int ret;

	if (cmd == NULL) {
		return -EINVAL;
	}
	if (data != NULL) {
		if (data->data == NULL || data->blocks == 0 ||
		    data->block_size == 0 ||
		    data->block_size > BCM2835_MAX_BLOCK_BYTES) {
			return -EINVAL;
		}
		/* The DMA engine moves 32-bit words, but its length is in
		 * bytes and it writes nothing past it, so a single block can
		 * be any size. A multi-block transfer whose block size isn't
		 * a multiple of 4 never completes (two 1-byte blocks on a
		 * Pi 3A+ never raised DATA_END), so refuse it.
		 */
		if (data->blocks > 1 && (data->block_size % 4) != 0) {
			return -ENOTSUP;
		}
	}

	ret = sdhc_bcm2835_build_cmd(cmd, data, &cmdtm);
	if (ret != 0) {
		return ret;
	}

	is_read = (cmdtm & SDHC_TRANSFER_MODE_READ) != 0;
	cmd_timeout_ms = cmd->timeout_ms ? cmd->timeout_ms
					 : BCM2835_SDHCI_CMD_TIMEOUT_MS;
	data_timeout_ms = (data && data->timeout_ms) ? data->timeout_ms
						     : cmd_timeout_ms;

	/* Reset the completion sems before firing so a stale give from the
	 * previous request (e.g. interleaved with a DAT0 busy ISR) can't
	 * race ahead of the new k_sem_take. PSTATE inhibit bits are
	 * guaranteed clear by IRQ ordering -- previous request returned
	 * only after CMD_COMPLETE (+ DATA_END if applicable) acked, which
	 * is also when the controller clears CMD_INHIBIT / DATA_INHIBIT.
	 * No defensive poll: if inhibit is somehow stuck, the new CMD53
	 * will time out and surface the error rather than mask it with a
	 * silent wait_inhibit fallback.
	 */
	k_sem_reset(&drvdata->cmd_done);
	if (data != NULL) {
		k_sem_reset(&drvdata->data_done);
	}

	if (data != NULL) {
		uint32_t blksizecnt = data->block_size |
				      ((uint32_t)data->blocks << 16);
		sys_write32(blksizecnt, base + SDHC_REG_BLOCK_SIZE);

		/* Arm the external DMA channel BEFORE the command fires; the
		 * controller starts moving bytes through the BUFFER FIFO as
		 * soon as it processes the data phase, and the FIFO can fill
		 * in microseconds on a multi-KB read.
		 */
		ret = sdhc_bcm2835_dma_prepare(dev, data, is_read);
		if (ret != 0) {
			return ret;
		}
	}

	sys_write32(cmd->arg, base + SDHC_REG_ARGUMENT1);
	sys_write32(cmdtm, base + SDHC_REG_TRANSFER_MODE);	/* fires command */

	if (k_sem_take(&drvdata->cmd_done, SYS_TIMEOUT_MS(cmd_timeout_ms)) != 0) {
		LOG_ERR("CMD%u arg=0x%08x: ISR timeout pstate=0x%08x int_status=0x%08x",
			cmd->opcode, cmd->arg,
			sys_read32(base + SDHC_REG_PRESENT_STATE),
			sys_read32(base + SDHC_REG_NORMAL_INT_STAT));
		(void)sdhc_bcm2835_soft_reset(dev, SDHC_SW_RESET_CMD);
		if (data != NULL) {
			sdhc_bcm2835_abort_data(dev);
		}
		return -ETIMEDOUT;
	}
	int_status = drvdata->cmd_status;

	if (int_status & BCM2835_SDHCI_CMD_ERRORS) {
		uint32_t cmd_err = int_status & BCM2835_SDHCI_CMD_ERRORS;

		/* Plain CMD_TIMEOUT (no CRC / end-bit / index error alongside)
		 * is expected for some probe commands -- e.g. CMD8 against
		 * legacy SDIO cards that do not implement it -- and the SD
		 * subsystem retries before falling back. Demote timeout-only
		 * to LOG_DBG; keep CRC / end-bit / index at LOG_ERR.
		 */
		if (cmd_err == BCM2835_SDHCI_ERROR_INT(SDHC_ERROR_INT_STAT_CMD_TIMEOUT)) {
			LOG_DBG("CMD%u arg=0x%08x: timeout (pstate=0x%08x)",
				cmd->opcode, cmd->arg,
				sys_read32(base + SDHC_REG_PRESENT_STATE));
		} else {
			LOG_ERR("CMD%u arg=0x%08x: int_status=0x%08x pstate=0x%08x",
				cmd->opcode, cmd->arg, int_status,
				sys_read32(base + SDHC_REG_PRESENT_STATE));
		}
		/* Reset the CMD state machine to recover from the error.
		 * Only reset the DATA state machine if this command had a
		 * data phase; CMD-only commands (CMD0/3/5/7/8/52) don't
		 * touch the DAT lines and pulsing RESET_DATA for them is
		 * unnecessary -- and on this silicon, the repeated
		 * RESET_DATA pulses during e.g. the 11 CMD8 retries of
		 * sd_init's SD-2.0 probe destabilise the DAT state machine
		 * for subsequent CMD53s.
		 */
		(void)sdhc_bcm2835_soft_reset(dev, SDHC_SW_RESET_CMD);
		if (data != NULL) {
			sdhc_bcm2835_abort_data(dev);
		}
		if (int_status & BCM2835_SDHCI_ERROR_INT(SDHC_ERROR_INT_STAT_CMD_TIMEOUT)) {
			return -ETIMEDOUT;
		}
		return -EIO;
	}

	sdhc_bcm2835_read_response(dev, cmd);

	if (data != NULL) {
		ret = sdhc_bcm2835_transfer_data(dev, data, is_read,
						 data_timeout_ms);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

/* Compute the 10-bit "divided clock mode" divider that yields the
 * largest SD bus clock <= target_hz, given clk_emmc as the input. The
 * SDHCI v3 spec defines the divisor as 2 * V where V is the 10-bit
 * value programmed into CLK_FREQ; V=0 means 1:1 (max base clock).
 *
 * V = ceil(clk_emmc / (2 * target_hz))
 *
 * Ceil-divide so the bus never runs *above* target_hz.
 */
static uint32_t sdhc_bcm2835_calc_clk_div(uint32_t clk_in, uint32_t target_hz)
{
	uint32_t divisor;

	if (target_hz == 0 || target_hz >= clk_in) {
		return 0;	/* V=0 => bus = clk_in */
	}

	divisor = (clk_in + (target_hz * 2) - 1) / (target_hz * 2);
	if (divisor > 0x3FF) {
		divisor = 0x3FF;	/* clamp to 10-bit */
	}
	return divisor;
}

static int sdhc_bcm2835_set_clock(const struct device *dev, uint32_t target_hz)
{
	uintptr_t base = DEVICE_MMIO_GET(dev);
	const struct sdhc_bcm2835_config *cfg = dev->config;
	uint32_t ctrl1;
	uint32_t divisor;

	if (target_hz == 0) {
		/* Gate the bus clock by clearing CLK_EN only. */
		ctrl1 = sys_read32(base + SDHC_REG_CLOCK_CTRL);
		ctrl1 &= ~SDHC_CLOCK_CONTROL_CARD;
		sys_write32(ctrl1, base + SDHC_REG_CLOCK_CTRL);
		return 0;
	}

	/* Single atomic CTL1 write with divider + DATA_TOUT + CLK_INTLEN +
	 * CLK_EN. The spec-suggested disable / configure / enable dance
	 * disturbs the DAT-side state machine on this silicon, causing the
	 * first CMD53 after sd_init's bus-config ramps to fire spurious
	 * DATA_CRC.
	 *
	 * The data timeout is the spec maximum, 2^27 SD clocks (~5.4 s at
	 * 25 MHz). The high-speed bit in HOST_CTRL1 is left alone: the
	 * silicon ignores it and speed comes from the divider.
	 */
	divisor = sdhc_bcm2835_calc_clk_div(cfg->clock_freq, target_hz);
	ctrl1 = (((divisor >> 8) & 0x3) << 6) |
		((divisor & 0xFF) << 8) |
		BCM2835_SDHCI_TIMEOUT_CTRL(SDHC_TIMEOUT_CTRL_MAX) |
		SDHC_CLOCK_CONTROL_INTERNAL |
		SDHC_CLOCK_CONTROL_CARD;
	sys_write32(ctrl1, base + SDHC_REG_CLOCK_CTRL);

	/* Wait for the internal clock to stabilise. */
	if (!WAIT_FOR((sys_read32(base + SDHC_REG_CLOCK_CTRL) &
		       SDHC_CLOCK_CONTROL_STABLE) != 0,
		      BCM2835_SDHCI_CLK_STABLE_US, k_busy_wait(10))) {
		return -ETIMEDOUT;
	}

	return 0;
}

static int sdhc_bcm2835_set_bus_width(const struct device *dev,
				      enum sdhc_bus_width width)
{
	uintptr_t base = DEVICE_MMIO_GET(dev);
	uint32_t ctrl0;

	if (width != SDHC_BUS_WIDTH1BIT && width != SDHC_BUS_WIDTH4BIT) {
		LOG_ERR("bus width %d not supported", width);
		return -ENOTSUP;
	}

	ctrl0 = sys_read32(base + SDHC_REG_HOST_CTRL1);

	ctrl0 &= ~(SDHC_HOST_CTRL1_WIDTH4 | SDHC_HOST_CTRL1_WIDTH8);
	if (width == SDHC_BUS_WIDTH4BIT) {
		ctrl0 |= SDHC_HOST_CTRL1_WIDTH4;
	}

	/* Reset the DAT state machine around the CTL0 write. A plain
	 * read-modify-write is not enough on this silicon: the first
	 * 4-bit data transfer after a width change spuriously fires
	 * DATA_CRC without it.
	 */
	(void)sdhc_bcm2835_soft_reset(dev, SDHC_SW_RESET_DATA);
	sys_write32(ctrl0, base + SDHC_REG_HOST_CTRL1);

	return 0;
}

static void sdhc_bcm2835_set_power(const struct device *dev,
				   enum sdhc_power power_mode)
{
	uintptr_t base = DEVICE_MMIO_GET(dev);
	uint32_t ctrl0 = sys_read32(base + SDHC_REG_HOST_CTRL1);
	const uint32_t power_on = BCM2835_SDHCI_POWER_CTRL(SDHC_POWER_CTRL_VOLTAGE_330 |
							   SDHC_POWER_CTRL_BUS_POWER);

	/* VOLTAGE_330 is all ones, so this clears the whole field */
	ctrl0 &= ~power_on;

	if (power_mode == SDHC_POWER_ON) {
		/* This silicon is 3.3V-only; there's no actual voltage
		 * switching to do, but the controller's state machine still
		 * wants the voltage select bits programmed alongside POWER.
		 */
		ctrl0 |= power_on;
	}

	sys_write32(ctrl0, base + SDHC_REG_HOST_CTRL1);
}

static int sdhc_bcm2835_set_io(const struct device *dev, struct sdhc_io *ios)
{
	struct sdhc_bcm2835_data *data = dev->data;
	int ret;

	/* The Zephyr SD core calls set_io for every state change (clock,
	 * width, power, voltage, timing). We always reprogram unconditionally
	 * rather than diffing against the cached host_io -- it's a few extra
	 * register writes during init and saves any state-tracking bug
	 * masking real hardware issues. The cached host_io stays for future
	 * read-only consumers (e.g. timeout calculation in request()).
	 */
	sdhc_bcm2835_set_power(dev, ios->power_mode);
	ret = sdhc_bcm2835_set_bus_width(dev, ios->bus_width);
	if (ret != 0) {
		return ret;
	}

	ret = sdhc_bcm2835_set_clock(dev, ios->clock);
	if (ret != 0) {
		return ret;
	}

	data->host_io = *ios;
	return 0;
}

static int sdhc_bcm2835_get_card_present(const struct device *dev)
{
	ARG_UNUSED(dev);
	/* The silicon has no card-detect line; whatever is wired to the
	 * EMMC port is assumed always present.
	 */
	return 1;
}

static int sdhc_bcm2835_card_busy(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

static int sdhc_bcm2835_get_host_props(const struct device *dev,
				       struct sdhc_host_props *props)
{
	const struct sdhc_bcm2835_config *cfg = dev->config;

	/* The CAPABILITIES register reads as zero on this controller,
	 * so report fixed values and the devicetree clock limits.
	 */
	memset(props, 0, sizeof(*props));
	props->f_min = cfg->min_bus_freq;
	props->f_max = cfg->max_bus_freq;
	props->host_caps.max_blk_len = 0;	/* 0 = 512 bytes */
	props->host_caps.high_spd_support = true;
	props->host_caps.vol_330_support = true;
	props->host_caps.drv_type_a_support = true;
	props->host_caps.drv_type_c_support = true;
	props->bus_4_bit_support = (cfg->bus_width == 4);
	props->is_spi = false;
	return 0;
}

/* Software reset of one or more controller domains. mask is any
 * combination of the SDHC_SW_RESET_* bits, which clear themselves when
 * the reset is done. The register shares a word with the clock control,
 * which must not be disturbed, hence the read-modify-write.
 */
static int sdhc_bcm2835_soft_reset(const struct device *dev, uint32_t mask)
{
	uintptr_t base = DEVICE_MMIO_GET(dev);
	uint32_t reset = BCM2835_SDHCI_SW_RESET(mask);

	sys_write32(sys_read32(base + SDHC_REG_CLOCK_CTRL) | reset,
		    base + SDHC_REG_CLOCK_CTRL);

	if (!WAIT_FOR((sys_read32(base + SDHC_REG_CLOCK_CTRL) & reset) == 0,
		      BCM2835_SDHCI_RESET_TIMEOUT_US, k_busy_wait(10))) {
		return -ETIMEDOUT;
	}

	return 0;
}

static int sdhc_bcm2835_reset(const struct device *dev)
{
	return sdhc_bcm2835_soft_reset(dev, SDHC_SW_RESET_ALL);
}


static int sdhc_bcm2835_init(const struct device *dev)
{
	const struct sdhc_bcm2835_config *cfg = dev->config;
	struct sdhc_bcm2835_data *drvdata = dev->data;
	int ret;

	if (!device_is_ready(cfg->dma_dev)) {
		LOG_ERR("%s: DMA controller %s not ready", dev->name,
			cfg->dma_dev->name);
		return -ENODEV;
	}
	k_sem_init(&drvdata->dma_done, 0, 1);
	k_sem_init(&drvdata->cmd_done, 0, 1);
	k_sem_init(&drvdata->data_done, 0, 1);

	/* MMIO mapping uses Device-nGnRE (early-write-ack permitted) on
	 * ARM64. Zephyr's default K_MEM_CACHE_NONE maps as Device-nGnRnE
	 * there; the BCM283x peripheral region is documented as Device-nGnRE.
	 * The AArch32 MMU driver does not expose the same subvariants, so
	 * K_MEM_CACHE_NONE (mapped as Device) is used on 32-bit builds.
	 */
	DEVICE_MMIO_MAP(dev, BCM2835_SDHCI_MMIO_FLAGS);

	/* Move any other pins off the controller before routing it to its
	 * own. Boards that need no such step leave the state out.
	 */
	ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_RELEASE);
	if (ret != 0 && ret != -ENOENT) {
		LOG_ERR("%s pinctrl release failed: %d", dev->name, ret);
		return ret;
	}

	ret = pinctrl_apply_state(cfg->pincfg, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		LOG_ERR("%s pinctrl apply failed: %d", dev->name, ret);
		return ret;
	}

	ret = sdhc_bcm2835_soft_reset(dev, SDHC_SW_RESET_ALL);
	if (ret != 0) {
		LOG_ERR("%s reset timeout", dev->name);
		return ret;
	}

	/* INT_ENABLE controls which bits get LATCHED into INT_STATUS (per
	 * SDHCI spec, independent of IRQ generation). SIGNAL_ENABLE
	 * controls which bits PROPAGATE to the ARM IRQ line.
	 *
	 * CMD_COMPLETE / DATA_END plus their error masks are both LATCHED
	 * and SIGNALED -- the request thread sleeps on cmd_done / data_done
	 * sems and the ISR captures status + gives the sem.
	 *
	 * CARD_INT is the SDIO async event from the chip; SDIO consumers
	 * opt in dynamically via sdhc_enable_interrupt(SDHC_INT_SDIO).
	 * Off at init so it does not fire before any consumer is ready.
	 *
	 * BUF_READ_READY / BUF_WRITE_READY are latched (in case a future
	 * PIO fallback wants to consume them) but not signaled -- data
	 * transfers go through external DMA + DATA_END.
	 */
	uintptr_t base = DEVICE_MMIO_GET(dev);
	uint32_t sig_en = SDHC_NORMAL_INT_STAT_CMD_COMPLETE |
			  SDHC_NORMAL_INT_STAT_TRANSFER_COMPLETE |
			  BCM2835_SDHCI_CMD_ERRORS | BCM2835_SDHCI_DATA_ERRORS;
	uint32_t int_en = sig_en | SDHC_NORMAL_INT_STAT_BUF_READ_READY |
			  SDHC_NORMAL_INT_STAT_BUF_WRITE_READY;

	sys_write32(int_en, base + SDHC_REG_NORMAL_INT_STAT_EN);
	sys_write32(sig_en, base + SDHC_REG_NORMAL_INT_SIG_EN);

	struct sdhc_io ios = {
		.clock = SDMMC_CLOCK_400KHZ,
		.bus_width = SDHC_BUS_WIDTH1BIT,
		.power_mode = SDHC_POWER_ON,
		.signal_voltage = SD_VOL_3_3_V,
	};
	ret = sdhc_bcm2835_set_io(dev, &ios);
	if (ret != 0) {
		LOG_ERR("%s set_io failed: %d", dev->name, ret);
		return ret;
	}

	/* Nothing after this can fail, so the channel never needs releasing */
	ret = dma_request_channel(cfg->dma_dev, NULL);
	if (ret < 0) {
		LOG_ERR("%s: dma_request_channel failed: %d", dev->name, ret);
		return ret;
	}
	drvdata->dma_channel = (uint32_t)ret;

	/* Wire the Arasan IRQ line. CARD_INT is left disabled at boot;
	 * the SDIO consumer opts in via .enable_interrupt(SDHC_INT_SDIO)
	 * once it is ready to handle wakes. CMD_COMPLETE / DATA_END
	 * (+ error masks) drive the request-thread completion path.
	 */
	cfg->irq_config_func();

	return 0;
}

/* SDHCI interrupt path --------------------------------------------------- */

/* ISR demuxes INT_STATUS into three concerns:
 *
 *   (a) CMD-completion bits (CMD_COMPLETE + CMD_ERROR_MASK). W1C-acked
 *       here, status captured in drvdata->cmd_status, cmd_done sem given;
 *       the request thread reads response + checks the captured status.
 *
 *   (b) DATA-completion bits (DATA_END + DATA_ERROR_MASK). Same pattern
 *       via data_status / data_done.
 *
 *   (c) SDIO CARD_INT (DAT1-low, level-sensitive). Special masking
 *       dance because INT_STATUS[CARD_INTERRUPT] continuously tracks
 *       DAT1 and cannot be W1C-acked. We mask BOTH INT_ENABLE and
 *       SIGNAL_ENABLE -- with INT_ENABLE off the STATUS bit stops
 *       tracking, so when the callback later calls
 *       sdhc_enable_interrupt() the controller does one fresh DAT1
 *       sample: IRQ re-fires only if the chip is *currently* driving
 *       DAT1 low. Masking SIGNAL_ENABLE alone is not enough -- a
 *       transient DAT1 low between cycles (e.g. CCCR-IENx-driven from
 *       F2 with no chip-side SDPCMD_INTSTATUS bit set) gates the STATUS
 *       bit through the next sdhc_enable_interrupt() call and storms
 *       the ISR.
 *
 * Edge-triggered W1C bits (CMD/DATA) are acked BEFORE the sem_give so
 * the IRQ can't re-fire on the same condition while the request thread
 * runs. CARD_INT keeps its level-sensitive dance.
 */
static void sdhc_bcm2835_isr(const struct device *dev)
{
	struct sdhc_bcm2835_data *drvdata = dev->data;
	uintptr_t base = DEVICE_MMIO_GET(dev);
	uint32_t status = sys_read32(base + SDHC_REG_NORMAL_INT_STAT);
	uint32_t cmd_bits  = status & (SDHC_NORMAL_INT_STAT_CMD_COMPLETE  |
				       BCM2835_SDHCI_CMD_ERRORS);
	uint32_t data_bits = status & (SDHC_NORMAL_INT_STAT_TRANSFER_COMPLETE      |
				       BCM2835_SDHCI_DATA_ERRORS);

	if (cmd_bits != 0) {
		sys_write32(cmd_bits, base + SDHC_REG_NORMAL_INT_STAT);
		drvdata->cmd_status = cmd_bits;
		k_sem_give(&drvdata->cmd_done);
	}

	if (data_bits != 0) {
		sys_write32(data_bits, base + SDHC_REG_NORMAL_INT_STAT);
		drvdata->data_status = data_bits;
		k_sem_give(&drvdata->data_done);
	}

	if (status & SDHC_NORMAL_INT_STAT_CARD) {
		uint32_t int_en = sys_read32(base + SDHC_REG_NORMAL_INT_STAT_EN);
		uint32_t sig_en = sys_read32(base + SDHC_REG_NORMAL_INT_SIG_EN);

		sys_write32(int_en & ~SDHC_NORMAL_INT_STAT_CARD,
			    base + SDHC_REG_NORMAL_INT_STAT_EN);
		sys_write32(sig_en & ~SDHC_NORMAL_INT_STAT_CARD,
			    base + SDHC_REG_NORMAL_INT_SIG_EN);
		if (drvdata->sdhc_cb != NULL) {
			drvdata->sdhc_cb(dev, SDHC_INT_SDIO,
					 drvdata->sdhc_cb_user_data);
		}
	}
}

static int sdhc_bcm2835_enable_interrupt(const struct device *dev,
					 sdhc_interrupt_cb_t callback,
					 int sources, void *user_data)
{
	struct sdhc_bcm2835_data *drvdata = dev->data;
	uintptr_t base = DEVICE_MMIO_GET(dev);
	uint32_t int_en;
	uint32_t sig_en;

	if (sources & ~SDHC_INT_SDIO) {
		/* Only CARD_INT plumbing today; card insert/remove would need
		 * extra wiring (the Pi has no detect line for the SDIO slot).
		 */
		return -ENOTSUP;
	}

	drvdata->sdhc_cb = callback;
	drvdata->sdhc_cb_user_data = user_data;

	/* Only the sources passed in stay enabled */
	int_en = sys_read32(base + SDHC_REG_NORMAL_INT_STAT_EN);
	sig_en = sys_read32(base + SDHC_REG_NORMAL_INT_SIG_EN);
	if (sources & SDHC_INT_SDIO) {
		int_en |= SDHC_NORMAL_INT_STAT_CARD;
		sig_en |= SDHC_NORMAL_INT_STAT_CARD;
	} else {
		int_en &= ~SDHC_NORMAL_INT_STAT_CARD;
		sig_en &= ~SDHC_NORMAL_INT_STAT_CARD;
	}
	sys_write32(int_en, base + SDHC_REG_NORMAL_INT_STAT_EN);
	sys_write32(sig_en, base + SDHC_REG_NORMAL_INT_SIG_EN);

	return 0;
}

static int sdhc_bcm2835_disable_interrupt(const struct device *dev, int sources)
{
	uintptr_t base = DEVICE_MMIO_GET(dev);

	if (sources & SDHC_INT_SDIO) {
		uint32_t int_en = sys_read32(base + SDHC_REG_NORMAL_INT_STAT_EN);
		uint32_t sig_en = sys_read32(base + SDHC_REG_NORMAL_INT_SIG_EN);

		sys_write32(int_en & ~SDHC_NORMAL_INT_STAT_CARD,
			    base + SDHC_REG_NORMAL_INT_STAT_EN);
		sys_write32(sig_en & ~SDHC_NORMAL_INT_STAT_CARD,
			    base + SDHC_REG_NORMAL_INT_SIG_EN);
	}
	return 0;
}

static DEVICE_API(sdhc, sdhc_bcm2835_api) = {
	.request = sdhc_bcm2835_request,
	.set_io = sdhc_bcm2835_set_io,
	.get_host_props = sdhc_bcm2835_get_host_props,
	.get_card_present = sdhc_bcm2835_get_card_present,
	.reset = sdhc_bcm2835_reset,
	.card_busy = sdhc_bcm2835_card_busy,
	.enable_interrupt = sdhc_bcm2835_enable_interrupt,
	.disable_interrupt = sdhc_bcm2835_disable_interrupt,
};

#define SDHC_BCM2835_INIT(inst)							\
	PINCTRL_DT_INST_DEFINE(inst);						\
	static void sdhc_bcm2835_irq_config_##inst(void)			\
	{									\
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority),	\
			    sdhc_bcm2835_isr, DEVICE_DT_INST_GET(inst), 0);	\
		irq_enable(DT_INST_IRQN(inst));					\
	}									\
	static const struct sdhc_bcm2835_config sdhc_bcm2835_cfg_##inst = {	\
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(inst)),			\
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),			\
		.dma_dev    = DEVICE_DT_GET(					\
				DT_INST_DMAS_CTLR_BY_NAME(inst, rx_tx)),	\
		.fifo_phys  = DT_INST_REG_ADDR(inst) + SDHC_REG_BUF_DATA_PORT,	\
		.dma_dreq   = DT_INST_DMAS_CELL_BY_NAME(inst, rx_tx, dreq),	\
		.clock_freq = DT_INST_PROP(inst, clock_frequency),		\
		.min_bus_freq = DT_INST_PROP(inst, min_bus_freq),		\
		.max_bus_freq = DT_INST_PROP(inst, max_bus_freq),		\
		.bus_width  = DT_INST_PROP(inst, bus_width),			\
		.irq_config_func = sdhc_bcm2835_irq_config_##inst,		\
	};									\
	static struct sdhc_bcm2835_data sdhc_bcm2835_data_##inst;		\
	DEVICE_DT_INST_DEFINE(inst,						\
			      sdhc_bcm2835_init,				\
			      NULL,						\
			      &sdhc_bcm2835_data_##inst,			\
			      &sdhc_bcm2835_cfg_##inst,				\
			      POST_KERNEL,					\
			      CONFIG_SDHC_INIT_PRIORITY,			\
			      &sdhc_bcm2835_api);

DT_INST_FOREACH_STATUS_OKAY(SDHC_BCM2835_INIT)
