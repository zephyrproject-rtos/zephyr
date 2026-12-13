/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * SD host controller on the PIO of the Raspberry Pi Pico series: the native SD bus with one or
 * four data lines at Default Speed. A clock master state machine (CM) drives CLK through
 * side-set, sends commands and write data and receives read data, the CRC status and busy. A
 * response receiver state machine (RR) follows CLK and shifts CMD in during a response window.
 *
 * The bus moves in phases. Between phases the CM is disabled and parked at halt with CLK low,
 * and nothing on the bus moves: the card allows the host to stop the clock, so the DMA never has
 * to keep pace. The request logic that runs over whole commands is in sdhc_rpi_pico_pio_seq.c,
 * the bus formats in sdhc_rpi_pico_pio_bus.c.
 */

#define DT_DRV_COMPAT raspberrypi_pico_sdhc_pio

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/misc/pio_rpi_pico/pio_rpi_pico.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/dt-bindings/dma/rpi-pico-dma-common.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/util.h>

#include <hardware/gpio.h>
#include <hardware/pio.h>

#include "sdhc_common.h"
#include "sdhc_rpi_pico_pio_bus.h"
#include "sdhc_rpi_pico_pio_seq.h"

LOG_MODULE_REGISTER(sdhc_rpi_pico_pio, CONFIG_SDHC_LOG_LEVEL);

/* Program addresses, relative to the load offset */
#define ADDR_CLK_RUN  0U
#define ADDR_TX       3U
#define ADDR_RX_IDLE  6U
#define ADDR_RX_START 9U
#define ADDR_RX_TOP   10U
#define ADDR_RX_IN    11U
#define ADDR_HALT     15U
#define ADDR_BUSY     16U
#define ADDR_CM_LAST  18U
#define ADDR_R_START  19U
#define ADDR_R_BITS   22U
#define ADDR_R_IN     24U

/*
 * The program, in one block. Clock master: side-set 1 bit (CLK), not optional, so every
 * instruction sets CLK; the side-set is bit 12 and a 4-bit delay bits 11 to 8. Response
 * receiver: no side-set, a 5-bit delay; it wraps from 24 to 22. Each jmp x-- loop entered with
 * X = n runs n + 1 times. Every way into halt passes an instruction with side 0, so the program
 * counter reads halt only once CLK is low.
 */
RPI_PICO_PIO_DEFINE_PROGRAM(
	sdhc_rpi_pico_pio, ADDR_R_BITS, ADDR_R_IN,
	/* clock master; JMP_PIN = DAT0 */
	0xb342, /*  0: clk_run: nop                 side 1 [3] */
	0x0340, /*  1:          jmp x--, clk_run    side 0 [3] */
	0x000f, /*  2:          jmp halt            side 0     */
	0x6304, /*  3: tx:      out pins, 4         side 0 [3] */
	0x1343, /*  4:          jmp x--, tx         side 1 [3] */
	0x000f, /*  5:          jmp halt            side 0     */
	0xb342, /*  6: rx_idle: nop                 side 1 [3] */
	0xa042, /*  7: dat_rx:  nop                 side 0     */
	0x02c6, /*  8:          jmp pin, rx_idle    side 0 [2] */
	0xb342, /*  9:          nop                 side 1 [3] */
	0xa042, /* 10: rx_top:  nop                 side 0     */
	0x4104, /* 11:          in pins, 4          side 0 [1] */
	0x8060, /* 12:          push iffull block   side 0     */
	0x134a, /* 13:          jmp x--, rx_top     side 1 [3] */
	0x000f, /* 14:          jmp halt            side 0     */
	0x000f, /* 15: halt:    jmp halt            side 0     */
	0xb342, /* 16: busy:    nop                 side 1 [3] */
	0x02cf, /* 17:          jmp pin, halt       side 0 [2] */
	0x0010, /* 18:          jmp busy            side 0     */
	/* response receiver; IN_BASE = JMP_PIN = CMD; init writes the CLK pin into the waits */
	0x2000, /* 19: r_start: wait 0 gpio CLK            */
	0x2180, /* 20:          wait 1 gpio CLK [1]        */
	0x00d3, /* 21:          jmp pin, r_start           */
	0x2000, /* 22: r_bits:  wait 0 gpio CLK            */
	0x2180, /* 23:          wait 1 gpio CLK [1]        */
	0x4001, /* 24:          in pins, 1                 */
);

/* CM cycles in one bus clock: 4 low and 4 high in every loop */
#define CM_CYCLES_PER_CLOCK 8U

/*
 * CM dividers 2 to 7 put its sample in or next to the change of the data; 8 leaves the card's
 * output delay its room at the 125 MHz and 150 MHz system clocks the timing was worked out for.
 */
#define DIV_MIN_SLOW 8U
#define DIV_MAX      65535U

/* Clocks of a command */
#define CMD_CLOCKS 48U

/* Response window: clocks for the card to start, then for the receiver's idle bits */
#define WINDOW_START_CLOCKS 128U
#define WINDOW_TAIL_CLOCKS  32U
#define RSP_CLOCKS_SHORT    48U
#define RSP_CLOCKS_LONG     136U

/* Clocks that complete a response that a short read block outran */
#define RSP_REST_CLOCKS 64U

/* Clocks the card needs at the end of a request, and before it shows busy */
#define END_CLOCKS      8U
#define READ_END_CLOCKS 9U

/*
 * CRC status token: its three bits and end bit, and the clocks whose duration bounds the wait
 * for its start, not a count of clocks the card gets.
 */
#define TOKEN_X            3U
#define TOKEN_START_CLOCKS 64U
#define TOKEN_BYTES        2U

/* Wait for the card to start a read block, which a host allows at least 100 ms */
#define READ_TIMEOUT_MS 100U

/* What a finish found in a receive phase */
#define RX_NO_START 0
#define RX_STARTED  1
#define RX_SLIPPED  2

#define RELEASE_DELAY                                                                              \
	K_MSEC(COND_CODE_1(CONFIG_SDHC_RPI_PICO_PIO_CARD_RELEASE,                                  \
			   (CONFIG_SDHC_RPI_PICO_PIO_CARD_RELEASE_DELAY_MS), (0)))

struct sdhc_rpi_pico_pio_config {
	const struct device *piodev;
	const struct pinctrl_dev_config *pcfg;
	const struct device *clk_dev;
	clock_control_subsys_t clk_id;
	const struct device *dma_dev;
	uint32_t tx_dma_channel;
	uint32_t rx_dma_channel;
	struct gpio_dt_spec cd;
	uint8_t clk_pin;
	uint8_t cmd_pin;
	uint8_t dat0_pin;
	struct sdhc_common_config common;
};

struct sdhc_rpi_pico_pio_data {
	struct sdhc_rpi_pico_pio_seq seq;
	struct k_mutex lock;
	struct k_sem dma_sem;
	struct k_work_delayable release_work;
	const struct device *dev;
	PIO pio;
	size_t cm;
	size_t rr;
	uint32_t offset;
	/* CM configuration shared by every phase */
	pio_sm_config cm_config;
	uint32_t clk_sys;
	uint32_t f_max;
	uint32_t clkdiv;
	uint32_t cmd_mask;
	/* CMD and the node's DAT pins */
	uint32_t bus_mask;
	uint8_t width;
	int dma_status;
	/*
	 * A channel that reported an error or had to be stopped is not started again, and no data
	 * phase runs: the DMA driver can neither clear a channel's error nor disable a channel
	 * that it stops.
	 */
	bool dma_failed;
	/* Stream of one data block; the chip has no data cache */
	uint8_t stream[SDHC_RPI_PICO_PIO_STREAM_MAX] __aligned(4);
};

enum cm_phase {
	CM_IDLE,
	CM_COMMAND,
	CM_WRITE,
	CM_RECEIVE,
};

static inline const struct sdhc_rpi_pico_pio_config *
host_config(const struct sdhc_rpi_pico_pio_data *data)
{
	return data->dev->config;
}

/* Smallest allowed divider whose bus clock does not exceed the rate; 0 when none fits */
static uint32_t clock_divider(uint32_t clk_sys, uint32_t rate)
{
	uint64_t clkdiv;

	if (rate == 0U) {
		return 0U;
	}

	clkdiv = DIV_ROUND_UP((uint64_t)clk_sys, (uint64_t)CM_CYCLES_PER_CLOCK * rate);
	if (clkdiv <= 1U) {
		return 1U;
	}

	clkdiv = MAX(clkdiv, DIV_MIN_SLOW);

	return (clkdiv <= DIV_MAX) ? (uint32_t)clkdiv : 0U;
}

/* Limit of a wait for the given clocks: twice their length, plus 1 ms */
static uint32_t phase_limit_ms(const struct sdhc_rpi_pico_pio_data *data, uint32_t clocks)
{
	uint64_t cycles = (uint64_t)clocks * CM_CYCLES_PER_CLOCK * data->clkdiv;

	return (uint32_t)DIV_ROUND_UP(2U * cycles * MSEC_PER_SEC, data->clk_sys) + 1U;
}

static uint32_t window_clocks(int words)
{
	uint32_t rsp =
		(words == SDHC_RPI_PICO_PIO_RSP_WORDS_LONG) ? RSP_CLOCKS_LONG : RSP_CLOCKS_SHORT;

	return WINDOW_START_CLOCKS + rsp + WINDOW_TAIL_CLOCKS;
}

static bool dat0_low(const struct sdhc_rpi_pico_pio_data *data)
{
	/* A pad's input reads its level whatever function drives the pad */
	return !gpio_get(host_config(data)->dat0_pin);
}

static bool cm_halted(const struct sdhc_rpi_pico_pio_data *data)
{
	return pio_sm_get_pc(data->pio, data->cm) == data->offset + ADDR_HALT;
}

/* Disables the CM and parks it at halt with CLK low */
static void cm_park(struct sdhc_rpi_pico_pio_data *data)
{
	pio_sm_set_enabled(data->pio, data->cm, false);
	if (!cm_halted(data)) {
		/* The restart drops a delay still pending from the interrupted instruction */
		pio_sm_restart(data->pio, data->cm);
		pio_sm_exec(data->pio, data->cm, pio_encode_jmp(data->offset + ADDR_HALT));
	}
}

static void cm_configure(struct sdhc_rpi_pico_pio_data *data, enum cm_phase phase)
{
	const struct sdhc_rpi_pico_pio_config *cfg = host_config(data);
	pio_sm_config c = data->cm_config;

	switch (phase) {
	case CM_COMMAND:
		sm_config_set_out_pins(&c, cfg->cmd_pin, 1);
		sm_config_set_out_shift(&c, false, true, 32);
		sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);
		break;
	case CM_WRITE:
		sm_config_set_out_pins(&c, cfg->dat0_pin, data->width);
		sm_config_set_out_shift(&c, false, true, 8);
		sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);
		break;
	case CM_RECEIVE:
		sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);
		break;
	default:
		break;
	}

	sm_config_set_clkdiv_int_frac8(&c, data->clkdiv, 0);
	/* Init applied the same pin mapping and checked it */
	(void)pio_sm_set_config(data->pio, data->cm, &c);
}

/* Sets the lines that a phase drives high, then makes them outputs; the others are released */
static void cm_drive(struct sdhc_rpi_pico_pio_data *data, uint32_t outputs)
{
	if (outputs != 0U) {
		pio_sm_set_pins_with_mask(data->pio, data->cm, outputs, outputs);
	}

	pio_sm_set_pindirs_with_mask(data->pio, data->cm, outputs, data->bus_mask);
}

/* The first steps of a phase: restart, configuration, then the lines the phase drives */
static void cm_begin(struct sdhc_rpi_pico_pio_data *data, enum cm_phase phase, uint32_t outputs)
{
	/* The pin helpers and the forced instructions need a CM that is not running */
	pio_sm_set_enabled(data->pio, data->cm, false);
	pio_sm_restart(data->pio, data->cm);
	cm_configure(data, phase);
	pio_sm_clear_fifos(data->pio, data->cm);
	cm_drive(data, outputs);
}

static void cm_load_x(struct sdhc_rpi_pico_pio_data *data, uint32_t x)
{
	pio_sm_put(data->pio, data->cm, x);
	pio_sm_exec(data->pio, data->cm, pio_encode_pull(false, true));
	pio_sm_exec(data->pio, data->cm, pio_encode_out(pio_x, 32));
}

static void cm_start(struct sdhc_rpi_pico_pio_data *data, uint32_t entry)
{
	pio_sm_exec(data->pio, data->cm, pio_encode_jmp(data->offset + entry));
	pio_sm_set_enabled(data->pio, data->cm, true);
}

/* Polls for the CM at halt; false leaves it running at the limit */
static bool cm_wait(const struct sdhc_rpi_pico_pio_data *data, uint32_t clocks)
{
	return WAIT_FOR(cm_halted(data), phase_limit_ms(data, clocks) * USEC_PER_MSEC, NULL);
}

/* Waits for the end of a phase that halts by itself */
static int cm_end(struct sdhc_rpi_pico_pio_data *data, uint32_t clocks)
{
	if (!cm_wait(data, clocks)) {
		LOG_ERR("%s: phase did not end", data->dev->name);
		cm_park(data);
		return -EIO;
	}

	pio_sm_set_enabled(data->pio, data->cm, false);

	return 0;
}

/* Stops both state machines and puts them back in their init state */
static void sms_reset(struct sdhc_rpi_pico_pio_data *data)
{
	pio_sm_set_enabled(data->pio, data->cm, false);
	pio_sm_set_enabled(data->pio, data->rr, false);
	pio_sm_restart(data->pio, data->cm);
	pio_sm_restart(data->pio, data->rr);
	pio_sm_clear_fifos(data->pio, data->cm);
	pio_sm_clear_fifos(data->pio, data->rr);
	pio_sm_exec(data->pio, data->cm, pio_encode_jmp(data->offset + ADDR_HALT));
	cm_drive(data, 0U);
}

static void channel_callback(const struct device *dev, void *user_data, uint32_t channel,
			     int status)
{
	struct sdhc_rpi_pico_pio_data *data = user_data;

	ARG_UNUSED(dev);
	ARG_UNUSED(channel);

	data->dma_status = status;
	k_sem_give(&data->dma_sem);
}

static void channel_fault(struct sdhc_rpi_pico_pio_data *data)
{
	LOG_ERR("%s: DMA error, no data transfer until the MCU is reset", data->dev->name);
	data->dma_failed = true;
	sms_reset(data);
}

/*
 * Starts a channel of a phase. The channel is idle: the phase before it completed, and one that
 * had to be stopped is not started again. A channel still busy is never started.
 */
static int channel_begin(struct sdhc_rpi_pico_pio_data *data, bool tx, size_t len)
{
	const struct sdhc_rpi_pico_pio_config *cfg = host_config(data);
	uint32_t channel = tx ? cfg->tx_dma_channel : cfg->rx_dma_channel;
	struct dma_block_config block;
	struct dma_config dma_cfg;
	struct dma_status status;
	int ret;

	ret = dma_get_status(cfg->dma_dev, channel, &status);
	if (ret < 0 || status.busy) {
		LOG_ERR("%s: DMA channel %u busy", data->dev->name, channel);
		return -EIO;
	}

	memset(&block, 0, sizeof(block));
	memset(&dma_cfg, 0, sizeof(dma_cfg));

	if (tx) {
		block.source_address = (uintptr_t)data->stream;
		block.dest_address = (uintptr_t)&data->pio->txf[data->cm];
		block.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		block.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		dma_cfg.channel_direction = MEMORY_TO_PERIPHERAL;
	} else {
		/* A byte read pops the whole entry; the pushed byte is in bits 7 to 0 */
		block.source_address = (uintptr_t)&data->pio->rxf[data->cm];
		block.dest_address = (uintptr_t)data->stream;
		block.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		block.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		dma_cfg.channel_direction = PERIPHERAL_TO_MEMORY;
	}

	block.block_size = len;
	dma_cfg.block_count = 1;
	dma_cfg.head_block = &block;
	dma_cfg.source_data_size = 1;
	dma_cfg.dest_data_size = 1;
	/* The DMA driver programs the request as the inverted slot */
	dma_cfg.dma_slot = RPI_PICO_DMA_DREQ_TO_SLOT(pio_get_dreq(data->pio, data->cm, tx));
	dma_cfg.dma_callback = channel_callback;
	dma_cfg.user_data = data;

	k_sem_reset(&data->dma_sem);

	ret = dma_config(cfg->dma_dev, channel, &dma_cfg);
	if (ret < 0) {
		return -EIO;
	}

	ret = dma_start(cfg->dma_dev, channel);
	if (ret < 0) {
		return -EIO;
	}

	return 0;
}

/* Waits for the channel of the running phase; -EAGAIN when it has not completed */
static int channel_wait(struct sdhc_rpi_pico_pio_data *data, k_timeout_t timeout)
{
	if (k_sem_take(&data->dma_sem, timeout) != 0) {
		return -EAGAIN;
	}

	if (data->dma_status < 0) {
		channel_fault(data);
		return -EIO;
	}

	return 0;
}

/* After a finished phase the channel must complete; one that does not is stopped */
static int channel_settle(struct sdhc_rpi_pico_pio_data *data, uint32_t channel, uint32_t x)
{
	int ret = channel_wait(data, K_MSEC(phase_limit_ms(data, x + 2U)));

	if (ret == -EAGAIN) {
		LOG_ERR("%s: DMA did not complete, no data transfer until the MCU is reset",
			data->dev->name);
		data->dma_failed = true;
		(void)dma_stop(host_config(data)->dma_dev, channel);
		return -EIO;
	}

	return ret;
}

/* Clocks with CMD and DAT released */
static int phase_clocks(struct sdhc_rpi_pico_pio_data *data, uint32_t count)
{
	if (count == 0U) {
		return 0;
	}

	cm_begin(data, CM_IDLE, 0U);
	cm_load_x(data, count - 1U);
	cm_start(data, ADDR_CLK_RUN);

	return cm_end(data, count);
}

static int phase_command(struct sdhc_rpi_pico_pio_data *data, uint8_t opcode, uint32_t arg)
{
	uint32_t words[SDHC_RPI_PICO_PIO_CMD_WORDS];
	int ret;

	sdhc_rpi_pico_pio_cmd_stream(opcode, arg, words);

	cm_begin(data, CM_COMMAND, data->cmd_mask);
	cm_load_x(data, CMD_CLOCKS - 1U);
	for (size_t i = 0; i < ARRAY_SIZE(words); i++) {
		pio_sm_put(data->pio, data->cm, words[i]);
	}

	cm_start(data, ADDR_TX);
	ret = cm_end(data, CMD_CLOCKS);
	/* The card answers on CMD */
	cm_drive(data, 0U);

	return ret;
}

static void rr_begin(struct sdhc_rpi_pico_pio_data *data)
{
	pio_sm_restart(data->pio, data->rr);
	pio_sm_clear_fifos(data->pio, data->rr);
	pio_sm_exec(data->pio, data->rr, pio_encode_jmp(data->offset + ADDR_R_START));
	pio_sm_set_enabled(data->pio, data->rr, true);
}

/* Stops the receiver and decodes its words; fewer than the response needs mean none came */
static int rr_end(struct sdhc_rpi_pico_pio_data *data, uint8_t opcode, uint32_t rsp_type, int words,
		  uint32_t response[4])
{
	uint32_t buf[SDHC_RPI_PICO_PIO_RSP_WORDS_LONG];

	pio_sm_set_enabled(data->pio, data->rr, false);

	if (pio_sm_get_rx_fifo_level(data->pio, data->rr) < (uint32_t)words) {
		return -ETIMEDOUT;
	}

	for (int i = 0; i < words; i++) {
		buf[i] = pio_sm_get(data->pio, data->rr);
	}

	return sdhc_rpi_pico_pio_rsp_decode(opcode, rsp_type, buf, response);
}

/* Starts a receive phase; len 0 leaves the FIFO to the CPU */
static int rx_begin(struct sdhc_rpi_pico_pio_data *data, uint32_t x, size_t len)
{
	int ret;

	cm_begin(data, CM_IDLE, 0U);
	/* Joining the RX FIFO disables the TX FIFO, so X goes in first */
	cm_load_x(data, x);
	cm_configure(data, CM_RECEIVE);

	if (len > 0U) {
		ret = channel_begin(data, false, len);
		if (ret < 0) {
			return ret;
		}
	}

	cm_start(data, ADDR_RX_IDLE);

	return 0;
}

/*
 * Ends a receive phase early, from where the CM stands. Before a start bit it jumps into the
 * loop, so the phase samples X + 1 meaningless nibbles and the DMA completes; after one the
 * phase runs out by itself. Never at halt: X has run out there.
 */
static int rx_finish(struct sdhc_rpi_pico_pio_data *data, uint32_t x)
{
	uint32_t pc;
	int state;

	pio_sm_set_enabled(data->pio, data->cm, false);
	pc = pio_sm_get_pc(data->pio, data->cm) - data->offset;

	if (pc == ADDR_HALT) {
		return RX_STARTED;
	}

	if (pc >= ADDR_RX_IDLE && pc < ADDR_RX_START) {
		pio_sm_restart(data->pio, data->cm);
		pio_sm_exec(data->pio, data->cm, pio_encode_jmp(data->offset + ADDR_RX_TOP));
		state = RX_NO_START;
	} else if (pc >= ADDR_RX_START && pc < ADDR_HALT) {
		/*
		 * At divider 1 a CM found between the falling edge and its sample lets the card
		 * launch the next bit during the pause, so the sample would take that bit.
		 */
		state = (data->clkdiv == 1U && pc == ADDR_RX_IN) ? RX_SLIPPED : RX_STARTED;
	} else {
		LOG_ERR("%s: CM at %u in a receive phase", data->dev->name, pc);
		cm_park(data);
		return -EIO;
	}

	pio_sm_set_enabled(data->pio, data->cm, true);
	if (cm_end(data, x + 2U) < 0) {
		return -EIO;
	}

	return state;
}

/* Ends a read phase that must stop early, with its channel */
static int rx_abort(struct sdhc_rpi_pico_pio_data *data, uint32_t x, bool dma_done)
{
	int ret = rx_finish(data, x);
	int err = 0;

	if (!dma_done) {
		err = channel_settle(data, host_config(data)->rx_dma_channel, x);
	}

	return (ret < 0 || err < 0) ? -EIO : 0;
}

/* Waits for a read phase to deliver its block: the card's access time, then the block's clocks */
static int rx_wait(struct sdhc_rpi_pico_pio_data *data, uint32_t x, uint32_t timeout_ms)
{
	int ret = channel_wait(data, K_MSEC(timeout_ms + phase_limit_ms(data, x + 2U)));

	if (ret == -EAGAIN) {
		/* A channel that the finish cannot complete is a defect, not a slow card */
		return (rx_abort(data, x, false) < 0) ? -EIO : -ETIMEDOUT;
	}

	if (ret < 0) {
		return ret;
	}

	return cm_end(data, x + 2U);
}

/* Reads the CRC status token that follows a written block */
static int rx_token(struct sdhc_rpi_pico_pio_data *data)
{
	uint32_t first;
	uint32_t second;
	int ret;

	ret = rx_begin(data, TOKEN_X, 0U);
	if (ret < 0) {
		return ret;
	}

	if (!cm_wait(data, TOKEN_START_CLOCKS + TOKEN_X + 2U)) {
		ret = rx_finish(data, TOKEN_X);
		if (ret < 0) {
			return ret;
		}

		if (ret != RX_STARTED) {
			/* No token, or one that cannot be read: the block fails */
			return -EIO;
		}
	} else {
		pio_sm_set_enabled(data->pio, data->cm, false);
	}

	if (pio_sm_get_rx_fifo_level(data->pio, data->cm) < TOKEN_BYTES) {
		return -EIO;
	}

	first = pio_sm_get(data->pio, data->cm);
	second = pio_sm_get(data->pio, data->cm);

	return sdhc_rpi_pico_pio_crc_token((uint8_t)first, (uint8_t)second);
}

static int bus_command(void *ctx, uint8_t opcode, uint32_t arg, uint32_t rsp_type,
		       uint32_t response[4])
{
	struct sdhc_rpi_pico_pio_data *data = ctx;
	int words = sdhc_rpi_pico_pio_rsp_words(rsp_type);
	int ret;

	if (words < 0) {
		return words;
	}

	ret = phase_command(data, opcode, arg);
	if (ret < 0) {
		return ret;
	}

	if (words == 0) {
		return sdhc_rpi_pico_pio_rsp_decode(opcode, rsp_type, NULL, response);
	}

	/* The receiver runs before the CM starts the window */
	rr_begin(data);
	ret = phase_clocks(data, window_clocks(words));
	if (ret < 0) {
		pio_sm_set_enabled(data->pio, data->rr, false);
		return ret;
	}

	return rr_end(data, opcode, rsp_type, words, response);
}

static int bus_busy_wait(void *ctx, uint32_t timeout_ms)
{
	struct sdhc_rpi_pico_pio_data *data = ctx;
	int ret;

	/* The card shows busy only after these clocks */
	ret = phase_clocks(data, END_CLOCKS);
	if (ret < 0) {
		return ret;
	}

	if (timeout_ms == 0U) {
		return dat0_low(data) ? -ETIMEDOUT : 0;
	}

	/* The card ends busy only on a clock edge, so the loop keeps clocking */
	cm_begin(data, CM_IDLE, 0U);
	cm_start(data, ADDR_BUSY);

	if (!WAIT_FOR(cm_halted(data), timeout_ms * USEC_PER_MSEC, k_usleep(100))) {
		cm_park(data);
		return -ETIMEDOUT;
	}

	pio_sm_set_enabled(data->pio, data->cm, false);

	return 0;
}

static int bus_clocks(void *ctx, uint32_t count)
{
	return phase_clocks(ctx, count);
}

/*
 * The response to CMD17, CMD18, CMD24, CMD25, CMD32, CMD33 and CMD38 carries this command's
 * errors, which the SD stack does not check.
 */
static int status_check(uint8_t opcode, const uint32_t response[4])
{
	switch (opcode) {
	case SD_READ_SINGLE_BLOCK:
	case SD_READ_MULTIPLE_BLOCK:
	case SD_WRITE_SINGLE_BLOCK:
	case SD_WRITE_MULTIPLE_BLOCK:
	case SD_ERASE_BLOCK_START:
	case SD_ERASE_BLOCK_END:
	case SD_ERASE_BLOCK_OPERATION:
		return (sdhc_rpi_pico_pio_status_errors(response[0], false) != 0U) ? -EBADMSG : 0;
	default:
		return 0;
	}
}

static int command_try(struct sdhc_rpi_pico_pio_data *data, struct sdhc_command *cmd)
{
	const uint8_t opcode = (uint8_t)cmd->opcode;
	const uint32_t rsp_type = cmd->response_type & SDHC_NATIVE_RESPONSE_MASK;
	int ret;

	ret = bus_command(data, opcode, cmd->arg, rsp_type, cmd->response);

	if (rsp_type == SD_RSP_TYPE_NONE) {
		return (ret < 0) ? ret : phase_clocks(data, END_CLOCKS);
	}

	if (opcode == SD_SELECT_CARD && (cmd->arg >> 16) != 0U && ret != -ETIMEDOUT) {
		/* A card selected while it still programs shows busy after its response */
		int busy = bus_busy_wait(data, SDHC_RPI_PICO_PIO_BUSY_TIMEOUT_MS);

		ret = (ret < 0) ? ret : busy;
	}

	if (ret < 0) {
		return ret;
	}

	return status_check(opcode, cmd->response);
}

static int read_try(struct sdhc_rpi_pico_pio_data *data, struct sdhc_command *cmd,
		    struct sdhc_data *sd_data)
{
	struct sdhc_rpi_pico_pio_seq *seq = &data->seq;
	const uint8_t opcode = (uint8_t)cmd->opcode;
	const uint32_t rsp_type = cmd->response_type & SDHC_NATIVE_RESPONSE_MASK;
	const bool multi = opcode == SD_READ_MULTIPLE_BLOCK;
	const int words = sdhc_rpi_pico_pio_rsp_words(rsp_type);
	uint32_t timeout_ms = READ_TIMEOUT_MS;
	uint8_t *buf = sd_data->data;
	bool dma_done = false;
	uint32_t limit;
	uint32_t start;
	size_t len;
	uint32_t x;
	int ret;

	if (words <= 0) {
		return -ENOTSUP;
	}

	ret = sdhc_rpi_pico_pio_read_stream(data->width, sd_data->block_size, &len, &x);
	if (ret < 0) {
		return ret;
	}

	if (sd_data->timeout_ms > 0 && (uint32_t)sd_data->timeout_ms < timeout_ms) {
		timeout_ms = (uint32_t)sd_data->timeout_ms;
	}

	ret = phase_command(data, opcode, cmd->arg);
	if (ret < 0) {
		return sdhc_rpi_pico_pio_seq_stop(seq, SDHC_RPI_PICO_PIO_STOP_FAILED, ret);
	}

	/* The response and the data may overlap: the block's phase clocks both */
	rr_begin(data);
	ret = rx_begin(data, x, len);
	if (ret < 0) {
		pio_sm_set_enabled(data->pio, data->rr, false);
		return sdhc_rpi_pico_pio_seq_stop(seq, SDHC_RPI_PICO_PIO_STOP_FAILED, ret);
	}

	limit = k_us_to_cyc_ceil32(phase_limit_ms(data, window_clocks(words)) * USEC_PER_MSEC);
	start = k_cycle_get_32();
	for (;;) {
		bool expired = limit <= k_cycle_get_32() - start;
		uint32_t level = pio_sm_get_rx_fifo_level(data->pio, data->rr);
		uint32_t pc;

		if (level >= (uint32_t)words) {
			break;
		}

		if (!multi && cm_halted(data)) {
			/*
			 * A short block can end before its response; the phase was the only source
			 * of clocks. The phase is over, so the CM is disabled as after every phase.
			 * Its channel completes first, since the clocks flush the FIFOs. A receiver
			 * past r_start needs only the rest of the response.
			 */
			pio_sm_set_enabled(data->pio, data->cm, false);
			pc = pio_sm_get_pc(data->pio, data->rr) - data->offset;
			ret = channel_settle(data, host_config(data)->rx_dma_channel, x);
			dma_done = true;
			if (ret == 0) {
				bool begun = level > 0U || (pc >= ADDR_R_BITS && pc <= ADDR_R_IN);

				ret = phase_clocks(data,
						   begun ? RSP_REST_CLOCKS : window_clocks(words));
			}

			break;
		}

		if (expired) {
			break;
		}
	}

	if (ret == 0) {
		ret = rr_end(data, opcode, rsp_type, words, cmd->response);
	} else {
		pio_sm_set_enabled(data->pio, data->rr, false);
	}

	if (ret == 0) {
		ret = status_check(opcode, cmd->response);
	}

	if (ret < 0) {
		/* A defect in the finish outweighs a missing response */
		if (rx_abort(data, x, dma_done) < 0 && ret == -ETIMEDOUT) {
			ret = -EIO;
		}

		return sdhc_rpi_pico_pio_seq_stop(seq, SDHC_RPI_PICO_PIO_STOP_FAILED, ret);
	}

	for (uint32_t i = 0U;; i++) {
		if (!dma_done) {
			ret = rx_wait(data, x, timeout_ms);
			if (ret < 0) {
				return sdhc_rpi_pico_pio_seq_stop(
					seq, SDHC_RPI_PICO_PIO_STOP_FAILED, ret);
			}
		}

		ret = sdhc_rpi_pico_pio_read_data(data->width, data->stream, sd_data->block_size,
						  buf + (size_t)i * sd_data->block_size);
		if (ret < 0) {
			return sdhc_rpi_pico_pio_seq_stop(seq, SDHC_RPI_PICO_PIO_STOP_FAILED, ret);
		}

		if (i + 1U == sd_data->blocks) {
			break;
		}

		ret = rx_begin(data, x, len);
		if (ret < 0) {
			return sdhc_rpi_pico_pio_seq_stop(seq, SDHC_RPI_PICO_PIO_STOP_FAILED, ret);
		}

		dma_done = false;
	}

	if (multi) {
		return sdhc_rpi_pico_pio_seq_stop(seq, SDHC_RPI_PICO_PIO_STOP_READ, 0);
	}

	/* The end bit is not sampled: these clocks give it and the card's 8 */
	return phase_clocks(data, READ_END_CLOCKS);
}

/* Moves one written block: data, CRC status, busy */
static int write_block(struct sdhc_rpi_pico_pio_data *data, const uint8_t *src, size_t size)
{
	size_t len;
	uint32_t x;
	int ret;

	ret = sdhc_rpi_pico_pio_write_stream(data->width, src, size, data->stream, &len, &x);
	if (ret < 0) {
		return ret;
	}

	cm_begin(data, CM_WRITE, BIT_MASK(data->width) << host_config(data)->dat0_pin);
	cm_load_x(data, x);
	ret = channel_begin(data, true, len);
	if (ret == 0) {
		cm_start(data, ADDR_TX);
		ret = channel_wait(data, K_MSEC(phase_limit_ms(data, x + 2U)));
		if (ret == -EAGAIN) {
			/* The CM takes every byte whatever the card does */
			LOG_ERR("%s: DMA did not complete, no data transfer until the MCU is reset",
				data->dev->name);
			data->dma_failed = true;
			cm_park(data);
			(void)dma_stop(host_config(data)->dma_dev,
				       host_config(data)->tx_dma_channel);
			ret = -EIO;
		} else if (ret == 0) {
			ret = cm_end(data, x + 2U);
		}
	}

	/* The card sends its CRC status on DAT0 */
	cm_drive(data, 0U);
	if (ret < 0) {
		return ret;
	}

	ret = rx_token(data);
	if (ret < 0) {
		return ret;
	}

	return bus_busy_wait(data, SDHC_RPI_PICO_PIO_BUSY_TIMEOUT_MS);
}

static int write_try(struct sdhc_rpi_pico_pio_data *data, struct sdhc_command *cmd,
		     struct sdhc_data *sd_data)
{
	struct sdhc_rpi_pico_pio_seq *seq = &data->seq;
	const uint8_t opcode = (uint8_t)cmd->opcode;
	const uint32_t rsp_type = cmd->response_type & SDHC_NATIVE_RESPONSE_MASK;
	const uint8_t *src = sd_data->data;
	int ret;

	ret = bus_command(data, opcode, cmd->arg, rsp_type, cmd->response);
	if (ret == 0) {
		ret = status_check(opcode, cmd->response);
	}

	if (ret < 0) {
		/* The card may have taken the command and wait for data */
		return sdhc_rpi_pico_pio_seq_stop(seq, SDHC_RPI_PICO_PIO_STOP_FAILED, ret);
	}

	for (uint32_t i = 0U; i < sd_data->blocks; i++) {
		ret = write_block(data, src + (size_t)i * sd_data->block_size, sd_data->block_size);
		if (ret < 0) {
			return sdhc_rpi_pico_pio_seq_stop(seq, SDHC_RPI_PICO_PIO_STOP_FAILED, ret);
		}
	}

	if (opcode == SD_WRITE_MULTIPLE_BLOCK) {
		ret = sdhc_rpi_pico_pio_seq_stop(seq, SDHC_RPI_PICO_PIO_STOP_WRITE, 0);
		if (ret < 0) {
			return ret;
		}
	}

	/* An error found while the card programs appears only in its next R1 */
	return sdhc_rpi_pico_pio_seq_write_status(seq, opcode == SD_WRITE_MULTIPLE_BLOCK);
}

/* A request of the stack, handed to the tries that the sequence file runs */
struct request_ctx {
	struct sdhc_rpi_pico_pio_data *data;
	struct sdhc_command *cmd;
	struct sdhc_data *sd_data;
};

static int request_try(void *ctx)
{
	const struct request_ctx *req = ctx;
	struct sdhc_rpi_pico_pio_data *data = req->data;
	struct sdhc_command *cmd = req->cmd;
	struct sdhc_data *sd_data = req->sd_data;

	if (sd_data == NULL) {
		return command_try(data, cmd);
	}

	if (data->dma_failed) {
		return -EIO;
	}

	if (cmd->opcode == SD_WRITE_SINGLE_BLOCK || cmd->opcode == SD_WRITE_MULTIPLE_BLOCK) {
		return write_try(data, cmd, sd_data);
	}

	return read_try(data, cmd, sd_data);
}

static void release_schedule(struct sdhc_rpi_pico_pio_data *data)
{
	if (IS_ENABLED(CONFIG_SDHC_RPI_PICO_PIO_CARD_RELEASE)) {
		(void)k_work_reschedule(&data->release_work, RELEASE_DELAY);
	}
}

static void release_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct sdhc_rpi_pico_pio_data *data =
		CONTAINER_OF(dwork, struct sdhc_rpi_pico_pio_data, release_work);
	enum sdhc_rpi_pico_pio_release release;

	/* A caller of the host may be preempted while it holds the bus */
	if (k_mutex_lock(&data->lock, K_NO_WAIT) != 0) {
		(void)k_work_reschedule(dwork, RELEASE_DELAY);
		return;
	}

	release = sdhc_rpi_pico_pio_seq_release(&data->seq, 0U);
	(void)k_mutex_unlock(&data->lock);

	if (release == SDHC_RPI_PICO_PIO_RELEASE_AGAIN) {
		(void)k_work_reschedule(dwork, RELEASE_DELAY);
	}
}

static int sdhc_rpi_pico_pio_request(const struct device *dev, struct sdhc_command *cmd,
				     struct sdhc_data *sd_data)
{
	struct sdhc_rpi_pico_pio_data *data = dev->data;
	const uint8_t opcode = (uint8_t)cmd->opcode;
	struct request_ctx req = {
		.data = data,
		.cmd = cmd,
		.sd_data = sd_data,
	};
	int ret;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	if (sd_data != NULL) {
		bool multi = opcode == SD_READ_MULTIPLE_BLOCK || opcode == SD_WRITE_MULTIPLE_BLOCK;

		if (sd_data->data == NULL || sd_data->block_size == 0U || sd_data->blocks == 0U) {
			return -EINVAL;
		}

		if (sd_data->block_size > SDHC_RPI_PICO_PIO_BLOCK_MAX ||
		    (!multi && sd_data->blocks != 1U)) {
			return -ENOTSUP;
		}
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	ret = sdhc_rpi_pico_pio_seq_request(&data->seq, opcode, cmd->arg, cmd->retries, request_try,
					    &req, cmd->response);
	if (ret == 0 && sd_data != NULL) {
		sd_data->bytes_xfered = sd_data->block_size * sd_data->blocks;
	}

	release_schedule(data);
	(void)k_mutex_unlock(&data->lock);

	/* A card status error is the card's answer: not tried again, and an I/O error here */
	return (ret == -EBADMSG) ? -EIO : ret;
}

static int sdhc_rpi_pico_pio_set_io(const struct device *dev, struct sdhc_io *ios)
{
	const struct sdhc_rpi_pico_pio_config *cfg = dev->config;
	struct sdhc_rpi_pico_pio_data *data = dev->data;
	uint32_t rate = (uint32_t)ios->clock;
	uint32_t clkdiv = 0U;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	if (ios->bus_mode == SDHC_BUSMODE_OPENDRAIN || ios->timing != SDHC_TIMING_LEGACY ||
	    ios->signal_voltage != SD_VOL_3_3_V) {
		return -ENOTSUP;
	}

	if (ios->bus_width != SDHC_BUS_WIDTH1BIT &&
	    (ios->bus_width != SDHC_BUS_WIDTH4BIT || cfg->common.bus_width != 4U)) {
		return -ENOTSUP;
	}

	/* A clock of 0 keeps the divider: the bus clock runs only during phases anyway */
	if (rate != 0U) {
		if (rate < cfg->common.min_bus_freq || rate > data->f_max) {
			return -ENOTSUP;
		}

		clkdiv = clock_divider(data->clk_sys, rate);
		if (clkdiv == 0U) {
			return -ENOTSUP;
		}
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	if (ios->power_mode == SDHC_POWER_OFF) {
		/* The supply stays on; the release leaves the card in its stand-by state */
		if (IS_ENABLED(CONFIG_SDHC_RPI_PICO_PIO_CARD_RELEASE)) {
			(void)sdhc_rpi_pico_pio_seq_release(&data->seq,
							    SDHC_RPI_PICO_PIO_BUSY_TIMEOUT_MS);
		}

		cm_park(data);
		cm_drive(data, 0U);
	}

	if (clkdiv != 0U) {
		data->clkdiv = clkdiv;
	}

	data->width = (uint8_t)ios->bus_width;

	(void)k_mutex_unlock(&data->lock);

	return 0;
}

static int sdhc_rpi_pico_pio_get_host_props(const struct device *dev, struct sdhc_host_props *props)
{
	const struct sdhc_rpi_pico_pio_config *cfg = dev->config;
	const struct sdhc_rpi_pico_pio_data *data = dev->data;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	memset(props, 0, sizeof(*props));
	sdhc_common_dt_props_init(props, &cfg->common);
	props->f_max = data->f_max;
	props->host_caps.vol_330_support = 1U;
	props->is_spi = false;

	return 0;
}

static int sdhc_rpi_pico_pio_card_busy(const struct device *dev)
{
	struct sdhc_rpi_pico_pio_data *data = dev->data;
	int ret;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	if (data->seq.released) {
		/* The release leaves no busy card behind */
		ret = 0;
	} else {
		ret = phase_clocks(data, END_CLOCKS);
		if (ret == 0) {
			ret = dat0_low(data) ? 1 : 0;
		}

		release_schedule(data);
	}

	(void)k_mutex_unlock(&data->lock);

	return ret;
}

static int sdhc_rpi_pico_pio_get_card_present(const struct device *dev)
{
	const struct sdhc_rpi_pico_pio_config *cfg = dev->config;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	if (cfg->cd.port == NULL) {
		return 1;
	}

	return gpio_pin_get_dt(&cfg->cd);
}

static int sdhc_rpi_pico_pio_reset(const struct device *dev)
{
	struct sdhc_rpi_pico_pio_data *data = dev->data;
	int ret;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	/* Pin control stays: applying it again would leave CLK undriven for a moment */
	(void)k_mutex_lock(&data->lock, K_FOREVER);
	sms_reset(data);
	/* The reset cannot recover a channel that failed */
	ret = data->dma_failed ? -EIO : 0;
	(void)k_mutex_unlock(&data->lock);

	return ret;
}

static DEVICE_API(sdhc, sdhc_rpi_pico_pio_api) = {
	.reset = sdhc_rpi_pico_pio_reset,
	.request = sdhc_rpi_pico_pio_request,
	.set_io = sdhc_rpi_pico_pio_set_io,
	.get_card_present = sdhc_rpi_pico_pio_get_card_present,
	.card_busy = sdhc_rpi_pico_pio_card_busy,
	.get_host_props = sdhc_rpi_pico_pio_get_host_props,
};

static int load_program(const struct sdhc_rpi_pico_pio_config *cfg,
			struct sdhc_rpi_pico_pio_data *data)
{
	const struct pio_program *base = RPI_PICO_PIO_GET_PROGRAM(sdhc_rpi_pico_pio);
	uint16_t words[ARRAY_SIZE(sdhc_rpi_pico_pio_program_instructions)];
	struct pio_program program = {
		.instructions = words,
		.length = ARRAY_SIZE(words),
		.origin = -1,
	};
	int ret;

	memcpy(words, base->instructions, sizeof(words));

	/* wait gpio takes the absolute pin number */
	words[ADDR_R_START] |= cfg->clk_pin;
	words[ADDR_R_START + 1U] |= cfg->clk_pin;
	words[ADDR_R_BITS] |= cfg->clk_pin;
	words[ADDR_R_BITS + 1U] |= cfg->clk_pin;

	if (!pio_can_add_program(data->pio, &program)) {
		return -EBUSY;
	}

	ret = pio_add_program(data->pio, &program);
	if (ret < 0) {
		return -EBUSY;
	}

	data->offset = (uint32_t)ret;

	return 0;
}

static int configure_sms(const struct sdhc_rpi_pico_pio_config *cfg,
			 struct sdhc_rpi_pico_pio_data *data)
{
	pio_sm_config c;
	int ret;

	c = pio_get_default_sm_config();
	sm_config_set_wrap(&c, data->offset + ADDR_CLK_RUN, data->offset + ADDR_CM_LAST);
	sm_config_set_sideset(&c, 1, false, false);
	sm_config_set_sideset_pins(&c, cfg->clk_pin);
	sm_config_set_in_pins(&c, cfg->dat0_pin);
	sm_config_set_jmp_pin(&c, cfg->dat0_pin);
	/*
	 * No autopush: push iffull pushes each byte, so a full RX FIFO stalls the CM after its
	 * sample was taken and not in the in instruction
	 */
	sm_config_set_in_shift(&c, false, false, 8);
	sm_config_set_out_pins(&c, cfg->cmd_pin, 1);
	sm_config_set_out_shift(&c, false, true, 32);
	sm_config_set_clkdiv_int_frac8(&c, data->clkdiv, 0);
	data->cm_config = c;

	ret = pio_sm_init(data->pio, data->cm, data->offset + ADDR_HALT, &c);
	if (ret < 0) {
		return -EINVAL;
	}

	c = pio_get_default_sm_config();
	sm_config_set_wrap(&c, data->offset + RPI_PICO_PIO_GET_WRAP_TARGET(sdhc_rpi_pico_pio),
			   data->offset + RPI_PICO_PIO_GET_WRAP(sdhc_rpi_pico_pio));
	sm_config_set_in_pins(&c, cfg->cmd_pin);
	sm_config_set_jmp_pin(&c, cfg->cmd_pin);
	sm_config_set_in_shift(&c, false, true, 32);
	sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);

	ret = pio_sm_init(data->pio, data->rr, data->offset + ADDR_R_START, &c);
	if (ret < 0) {
		return -EINVAL;
	}

	return 0;
}

static int sdhc_rpi_pico_pio_init(const struct device *dev)
{
	static const struct sdhc_rpi_pico_pio_bus_ops bus_ops = {
		.command = bus_command,
		.busy_wait = bus_busy_wait,
		.clocks = bus_clocks,
	};
	const struct sdhc_rpi_pico_pio_config *cfg = dev->config;
	struct sdhc_rpi_pico_pio_data *data = dev->data;
	uint32_t clk_mask = BIT(cfg->clk_pin);
	int ret;

	data->dev = dev;
	data->width = SDHC_BUS_WIDTH1BIT;
	data->cmd_mask = BIT(cfg->cmd_pin);
	data->bus_mask = data->cmd_mask | (BIT_MASK(cfg->common.bus_width) << cfg->dat0_pin);
	(void)k_mutex_init(&data->lock);
	(void)k_sem_init(&data->dma_sem, 0, 1);
	k_work_init_delayable(&data->release_work, release_work_handler);
	sdhc_rpi_pico_pio_seq_init(&data->seq, &bus_ops, data);

	if (!device_is_ready(cfg->piodev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->piodev);
		return -ENODEV;
	}

	if (!device_is_ready(cfg->dma_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->dma_dev);
		return -ENODEV;
	}

	if (!device_is_ready(cfg->clk_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->clk_dev);
		return -ENODEV;
	}

	if (cfg->cd.port != NULL && !gpio_is_ready_dt(&cfg->cd)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->cd.port);
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clk_dev, cfg->clk_id);
	if (ret < 0) {
		LOG_ERR("%s: clock not turned on (%d)", dev->name, ret);
		return ret;
	}

	ret = clock_control_get_rate(cfg->clk_dev, cfg->clk_id, &data->clk_sys);
	if (ret < 0) {
		LOG_ERR("%s: clock rate not read (%d)", dev->name, ret);
		return ret;
	}

	/*
	 * The stack may ask for any clock up to max-bus-freq, and set_io runs the bus at the
	 * fastest clock that does not exceed the request. The fastest is clk_sys / 8, rounded up
	 * here so that a request of f_max gets divider 1.
	 */
	data->f_max =
		MIN(cfg->common.max_bus_freq, DIV_ROUND_UP(data->clk_sys, CM_CYCLES_PER_CLOCK));
	/* The identification clock until the stack sets one */
	data->clkdiv = clock_divider(data->clk_sys, cfg->common.min_bus_freq);
	if (data->clkdiv == 0U) {
		data->clkdiv = DIV_MAX;
	}

	ret = pio_rpi_pico_allocate_sm(cfg->piodev, &data->cm);
	if (ret < 0) {
		LOG_ERR("%s: no state machine for the clock master (%d)", dev->name, ret);
		return ret;
	}

	ret = pio_rpi_pico_allocate_sm(cfg->piodev, &data->rr);
	if (ret < 0) {
		LOG_ERR("%s: no state machine for the response receiver (%d)", dev->name, ret);
		return ret;
	}

	data->pio = pio_rpi_pico_get_pio(cfg->piodev);

	ret = load_program(cfg, data);
	if (ret < 0) {
		LOG_ERR("%s: no room for the program", dev->name);
		return ret;
	}

	ret = configure_sms(cfg, data);
	if (ret < 0) {
		LOG_ERR("%s: state machines not configured (%d)", dev->name, ret);
		return ret;
	}

	/* CMD and DAT go high before they ever become outputs; only CLK is driven */
	pio_sm_set_pins_with_mask(data->pio, data->cm, data->bus_mask, clk_mask | data->bus_mask);
	pio_sm_set_pindirs_with_mask(data->pio, data->cm, clk_mask, clk_mask | data->bus_mask);
	pio_sm_exec(data->pio, data->cm, pio_encode_jmp(data->offset + ADDR_HALT));

	if (cfg->cd.port != NULL) {
		ret = gpio_pin_configure_dt(&cfg->cd, GPIO_INPUT);
		if (ret < 0) {
			LOG_ERR("%s: card detect GPIO not configured (%d)", dev->name, ret);
			return ret;
		}
	}

	/* Last: the pads switch to the PIO with CLK already driven low */
	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("%s: pin control not applied (%d)", dev->name, ret);
		return ret;
	}

	return 0;
}

#define SDHC_RPI_PICO_PIO_GROUP(inst, group)                                                       \
	DT_CHILD(DT_INST_PINCTRL_BY_NAME(inst, default, 0), group)

#define SDHC_RPI_PICO_PIO_PIN(inst, group, idx)                                                    \
	DT_INST_RPI_PICO_PIO_PIN_BY_NAME(inst, default, 0, group, idx)

#define SDHC_RPI_PICO_PIO_DAT_CONSECUTIVE(inst)                                                    \
	COND_CODE_1(DT_PROP_HAS_IDX(SDHC_RPI_PICO_PIO_GROUP(inst, dat_pins), pinmux, 3),           \
		    ((SDHC_RPI_PICO_PIO_PIN(inst, dat_pins, 1) ==                                  \
		      SDHC_RPI_PICO_PIO_PIN(inst, dat_pins, 0) + 1) &&                             \
		     (SDHC_RPI_PICO_PIO_PIN(inst, dat_pins, 2) ==                                  \
		      SDHC_RPI_PICO_PIO_PIN(inst, dat_pins, 0) + 2) &&                             \
		     (SDHC_RPI_PICO_PIO_PIN(inst, dat_pins, 3) ==                                  \
		      SDHC_RPI_PICO_PIO_PIN(inst, dat_pins, 0) + 3)),                              \
		    (true))

/* A pin outside the DAT pins, which are consecutive */
#define SDHC_RPI_PICO_PIO_NOT_DAT(inst, pin)                                                       \
	((pin) < SDHC_RPI_PICO_PIO_PIN(inst, dat_pins, 0) ||                                       \
	 (pin) >= SDHC_RPI_PICO_PIO_PIN(inst, dat_pins, 0) + DT_INST_PROP(inst, bus_width))

#define SDHC_RPI_PICO_PIO_PINS_DISTINCT(inst)                                                      \
	(SDHC_RPI_PICO_PIO_PIN(inst, clk_pins, 0) != SDHC_RPI_PICO_PIO_PIN(inst, cmd_pins, 0) &&   \
	 SDHC_RPI_PICO_PIO_NOT_DAT(inst, SDHC_RPI_PICO_PIO_PIN(inst, clk_pins, 0)) &&              \
	 SDHC_RPI_PICO_PIO_NOT_DAT(inst, SDHC_RPI_PICO_PIO_PIN(inst, cmd_pins, 0)))

/* The driver drives the pins through 32-bit masks */
#define SDHC_RPI_PICO_PIO_PINS_LOW(inst)                                                           \
	(SDHC_RPI_PICO_PIO_PIN(inst, clk_pins, 0) < 32 &&                                          \
	 SDHC_RPI_PICO_PIO_PIN(inst, cmd_pins, 0) < 32 &&                                          \
	 SDHC_RPI_PICO_PIO_PIN(inst, dat_pins, 0) + DT_INST_PROP(inst, bus_width) <= 32)

#define SDHC_RPI_PICO_PIO_INIT(inst)                                                               \
	BUILD_ASSERT(DT_INST_PROP(inst, bus_width) == 1 || DT_INST_PROP(inst, bus_width) == 4,     \
		     "bus-width must be 1 or 4");                                                  \
	BUILD_ASSERT(DT_INST_PROP(inst, min_bus_freq) <= SDMMC_CLOCK_400KHZ &&                     \
			     DT_INST_PROP(inst, max_bus_freq) >= SDMMC_CLOCK_400KHZ,               \
		     "min-bus-freq and max-bus-freq must allow 400 kHz");                          \
	BUILD_ASSERT(DT_PROP_LEN(SDHC_RPI_PICO_PIO_GROUP(inst, clk_pins), pinmux) == 1 &&          \
			     DT_PROP_LEN(SDHC_RPI_PICO_PIO_GROUP(inst, cmd_pins), pinmux) == 1,    \
		     "clk-pins and cmd-pins must hold one pin each");                              \
	BUILD_ASSERT(DT_PROP_LEN(SDHC_RPI_PICO_PIO_GROUP(inst, dat_pins), pinmux) ==               \
			     DT_INST_PROP(inst, bus_width),                                        \
		     "dat-pins must hold one pin per data line");                                  \
	BUILD_ASSERT(SDHC_RPI_PICO_PIO_DAT_CONSECUTIVE(inst),                                      \
		     "dat-pins must be consecutive, DAT0 first");                                  \
	BUILD_ASSERT(SDHC_RPI_PICO_PIO_PINS_DISTINCT(inst),                                        \
		     "CLK, CMD and DAT must be different pins");                                   \
	BUILD_ASSERT(DT_PROP_OR(DT_INST_PARENT(inst), gpio_base, 0) == 0,                          \
		     "The PIO block must have GPIO base 0");                                       \
	BUILD_ASSERT(DT_CHILD_NUM_STATUS_OKAY(DT_INST_PARENT(inst)) == 1,                          \
		     "The PIO block must have no other enabled child");                            \
	BUILD_ASSERT(SDHC_RPI_PICO_PIO_PINS_LOW(inst), "Bus pins must be GPIO 0 to 31");           \
	BUILD_ASSERT(DT_SAME_NODE(DT_INST_DMAS_CTLR_BY_NAME(inst, tx),                             \
				  DT_INST_DMAS_CTLR_BY_NAME(inst, rx)),                            \
		     "Both DMA channels must be on one controller");                               \
                                                                                                   \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
                                                                                                   \
	static const struct sdhc_rpi_pico_pio_config sdhc_rpi_pico_pio_config_##inst = {           \
		.piodev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                     \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                               \
		.clk_id = (clock_control_subsys_t)DT_INST_PHA_BY_IDX(inst, clocks, 0, clk_id),     \
		.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(inst, tx)),                     \
		.tx_dma_channel = DT_INST_DMAS_CELL_BY_NAME(inst, tx, channel),                    \
		.rx_dma_channel = DT_INST_DMAS_CELL_BY_NAME(inst, rx, channel),                    \
		.cd = GPIO_DT_SPEC_INST_GET_OR(inst, cd_gpios, {0}),                               \
		.clk_pin = SDHC_RPI_PICO_PIO_PIN(inst, clk_pins, 0),                               \
		.cmd_pin = SDHC_RPI_PICO_PIO_PIN(inst, cmd_pins, 0),                               \
		.dat0_pin = SDHC_RPI_PICO_PIO_PIN(inst, dat_pins, 0),                              \
		.common = SDHC_COMMON_CONFIG_DT_INST_INIT(inst),                                   \
	};                                                                                         \
                                                                                                   \
	static struct sdhc_rpi_pico_pio_data sdhc_rpi_pico_pio_data_##inst;                        \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, sdhc_rpi_pico_pio_init, NULL, &sdhc_rpi_pico_pio_data_##inst,  \
			      &sdhc_rpi_pico_pio_config_##inst, POST_KERNEL,                       \
			      CONFIG_SDHC_INIT_PRIORITY, &sdhc_rpi_pico_pio_api);

DT_INST_FOREACH_STATUS_OKAY(SDHC_RPI_PICO_PIO_INIT)
