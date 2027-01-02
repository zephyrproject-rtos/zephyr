/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Pulse IO backend on Raspberry Pi RP2040/RP2350 PIO state machines.
 *
 * One devicetree node is one channel (index 0), TX only, SYMBOL and CELL mode.
 * Every symbol (or every non-empty half of a cell) becomes one 32-bit word for
 * the PIO TX FIFO:
 *
 *   bit 0       line level
 *   bits 31..1  loop count x
 *
 * and the PIO program holds the level for x + PIO_TX_OVERHEAD_CYCLES system
 * clock cycles. A DMA channel moves the words into the FIFO.
 */

#define DT_DRV_COMPAT raspberrypi_pico_pio_pulse_io

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/misc/pio_rpi_pico/pio_rpi_pico.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pulse_io.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#if defined(CONFIG_SOC_SERIES_RP2040)
#include <zephyr/dt-bindings/dma/rpi-pico-dma-rp2040.h>
#elif defined(CONFIG_SOC_SERIES_RP2350)
#include <zephyr/dt-bindings/dma/rpi-pico-dma-rp2350.h>
#endif

#include <hardware/clocks.h>
#include <hardware/pio.h>

LOG_MODULE_REGISTER(pulse_io_rpi_pico_pio, CONFIG_PULSE_IO_LOG_LEVEL);

#define PULSE_IO_PIO_TX_HANDLE ((struct pulse_io_channel *)1)

#define PIO_TX_CHANNEL 0U

/*
 * Cycle accounting of the transmit program (see pio_tx below), all in PIO
 * cycles at clkdiv 1:
 *
 *   0: out pins, 1     pin changes at the end of this cycle (1 cycle)
 *   1: out x, 31       loads the count x                    (1 cycle)
 *   2: jmp x--, 2      taken x times, then falls through    (x + 1 cycles)
 *   0: out pins, 1     the next symbol, pin changes again   (1 cycle)
 *
 * From one pin change to the next that is 1 + (x + 1) + 1 = x + 3 cycles, so a
 * symbol of N cycles needs x = N - 3.
 *
 * Autopull adds no cycle as long as the FIFO is not empty: the OSR is
 * refilled in the same cycle as the OUT that shifts out its last bit
 * (RP2350 datasheet 11.5.4.2, "the hardware is capable of refilling the OSR
 * simultaneously with shifting out the last of the shift data"). Here
 * "out pins, 1" and "out x, 31" use exactly the 32-bit threshold, so the
 * refill happens during "out x, 31". If the FIFO runs dry, the next OUT
 * pays one extra cycle (pull then stall), so symbols of less than a few
 * cycles can underrun when DMA cannot keep up. The value is confirmed by
 * measurement, not by the datasheet alone.
 */
#define PIO_TX_OVERHEAD_CYCLES 3U

/* The loop count x is the 31 bits above the level bit. */
#define PIO_TX_MAX_COUNT BIT_MASK(31)

/* TX FIFO depth when the RX FIFO is joined to it. */
#define PIO_TX_FIFO_DEPTH 8U

/* Completion polling: 1 us spins first, then sleeps of PIO_TX_SLOW_POLL_US. */
#define PIO_TX_FAST_POLLS   200U
#define PIO_TX_SLOW_POLL_US 100U

/*
 * 0: out pins, 1   0x6001
 * 1: out x, 31     0x603f
 * 2: jmp x--, 2    0x0042 (relocated by pio_add_program())
 */
RPI_PICO_PIO_DEFINE_PROGRAM(pio_tx, 0, 2, 0x6001, 0x603f, 0x0042);

struct pio_config {
	const struct device *piodev;
	const struct pinctrl_dev_config *pcfg;
	const struct device *tx_dma_dev;
	uint32_t *tx_buf;
	size_t tx_buf_words;
	uint32_t tx_dma_channel;
	uint8_t tx_pin;
};

struct pio_tx_data {
	struct k_mutex lock;
	struct k_sem done;
	struct k_spinlock run_lock;
	pio_sm_config sm_config;
	atomic_t in_use;
	bool running;
	bool canceled;
	bool configured;
	bool idle_high;
	bool cell_mode;
	volatile int dma_status;
	uint32_t resolution_hz;
	uint32_t clk_hz;
	uint32_t cell_period;
	uint32_t period_cycles;
	uint32_t offset;
	size_t sm;
};

struct pio_data {
	struct pio_tx_data tx;
};

static bool tx_channel_valid(const struct device *dev, struct pulse_io_channel *chan)
{
	struct pio_data *data = dev->data;

	return (chan == PULSE_IO_PIO_TX_HANDLE) && (atomic_get(&data->tx.in_use) != 0);
}

static bool is_canceled(struct pio_tx_data *data)
{
	k_spinlock_key_t key = k_spin_lock(&data->run_lock);
	bool canceled = data->canceled;

	k_spin_unlock(&data->run_lock, key);

	return canceled;
}

static int dma_halt(const struct device *dma_dev, uint32_t dma_channel)
{
	struct dma_status status;

	(void)dma_stop(dma_dev, dma_channel);

	/* dma_stop() only requests the abort; a busy channel ignores dma_start(). */
	for (int i = 0; i < 1000; i++) {
		if ((dma_get_status(dma_dev, dma_channel, &status) != 0) || !status.busy) {
			return 0;
		}

		k_busy_wait(1);
	}

	LOG_ERR("DMA channel %u is still busy 1 ms after dma_stop()", dma_channel);

	return -EIO;
}

/*
 * The steps of pio_sm_init() without its disable: that is a read-modify-write
 * of the CTRL register that all state machines of the PIO share, so a stop()
 * of another instance landing inside it would be undone. The caller disables
 * the state machine through the atomic clear alias first and enables it again
 * through the set alias. The restarts below already use the set alias.
 *
 * Returns the error of pio_sm_set_config(): the pins of the configuration do
 * not fit the GPIO base of the PIO (RP2350B).
 */
static int sm_reset(PIO pio, uint sm, uint offset, const pio_sm_config *sm_config)
{
	const uint32_t fdebug_sm_mask = BIT(PIO_FDEBUG_TXOVER_LSB) | BIT(PIO_FDEBUG_RXUNDER_LSB) |
					BIT(PIO_FDEBUG_TXSTALL_LSB) | BIT(PIO_FDEBUG_RXSTALL_LSB);
	int ret;

	ret = pio_sm_set_config(pio, sm, sm_config);
	if (ret != PICO_OK) {
		return ret;
	}

	pio_sm_clear_fifos(pio, sm);
	/* The sticky FDEBUG flags are write-1-to-clear: only this state machine's bits. */
	pio->fdebug = fdebug_sm_mask << sm;
	pio_sm_restart(pio, sm);
	pio_sm_clkdiv_restart(pio, sm);
	pio_sm_exec(pio, sm, pio_encode_jmp(offset));

	return PICO_OK;
}

/*
 * Bring the state machine back to a known idle state: stopped DMA, empty FIFO,
 * PC at the program start, OSR empty, line at the idle level, state machine
 * running and waiting for data in "out pins, 1".
 *
 * sm_reset() is used rather than pio_sm_restart() alone because it also
 * rewrites the configuration, clears the FIFOs and the sticky FDEBUG flags and
 * jumps to the program start. It does not touch the pin output latch, and the
 * pin write below goes first, so the line moves at most once, from wherever it
 * was straight to the idle level.
 *
 * Returns -EIO if the DMA channel did not stop (the rest is restored anyway)
 * or if the configuration was rejected (the state machine stays disabled).
 *
 * Caller holds the TX lock.
 */
static int sm_restore_idle(const struct device *dev)
{
	const struct pio_config *config = dev->config;
	struct pio_data *data = dev->data;
	struct pio_tx_data *tx = &data->tx;
	PIO pio = pio_rpi_pico_get_pio(config->piodev);
	int ret;

	hw_clear_bits(&pio->ctrl, 1U << tx->sm);
	ret = dma_halt(config->tx_dma_dev, config->tx_dma_channel);

	pio_sm_set_pins_with_mask64(pio, tx->sm, tx->idle_high ? BIT64(config->tx_pin) : 0U,
				    BIT64(config->tx_pin));
	if (sm_reset(pio, tx->sm, tx->offset, &tx->sm_config) != PICO_OK) {
		return -EIO;
	}

	hw_set_bits(&pio->ctrl, 1U << tx->sm);

	return ret;
}

/*
 * Stop the state machine and put the line at the idle level right now. Only
 * register accesses: no blocking, no logging, no sleeping, so it is safe from
 * an ISR and under run_lock. The enable bit is cleared through the atomic
 * clear alias of PIO CTRL (pio_sm_set_enabled() is a read-modify-write of the
 * CTRL register that all state machines of the PIO share), and only after that
 * the pin is forced; the order keeps the running program from driving the
 * line again. The DMA channel, the FIFOs and the program counter are left for
 * sm_restore_idle() in the transmitting thread.
 */
static void sm_force_idle(const struct device *dev)
{
	const struct pio_config *config = dev->config;
	struct pio_data *data = dev->data;
	struct pio_tx_data *tx = &data->tx;
	PIO pio = pio_rpi_pico_get_pio(config->piodev);

	hw_clear_bits(&pio->ctrl, 1U << tx->sm);
	pio_sm_set_pins_with_mask64(pio, tx->sm, tx->idle_high ? BIT64(config->tx_pin) : 0U,
				    BIT64(config->tx_pin));
}

/*
 * Cut a running frame: the state machine is stopped and the line is at the idle
 * level when this returns. The transmitting thread is woken and restores the
 * rest (DMA, FIFOs, program counter) itself.
 */
static void cancel_transmit(const struct device *dev)
{
	struct pio_data *data = dev->data;
	struct pio_tx_data *tx = &data->tx;
	k_spinlock_key_t key = k_spin_lock(&tx->run_lock);

	if (tx->running) {
		tx->canceled = true;
		sm_force_idle(dev);
		k_sem_give(&tx->done);
	}

	k_spin_unlock(&tx->run_lock, key);
}

/* The frame is over when the FIFO is empty and the program waits in "out pins". */
static bool sm_is_idle(PIO pio, uint sm, uint offset)
{
	return pio_sm_is_tx_fifo_empty(pio, sm) && (pio_sm_get_pc(pio, sm) == offset);
}

/*
 * Check twice with a gap that is much longer than the program: while the last
 * symbols drain, the PC passes through the program start once more (the
 * terminator word's "out pins") with an empty FIFO.
 */
static bool sm_is_done(PIO pio, uint sm, uint offset)
{
	if (!sm_is_idle(pio, sm, offset)) {
		return false;
	}

	k_busy_wait(1);

	return sm_is_idle(pio, sm, offset);
}

static void pio_tx_dma_callback(const struct device *dma_dev, void *user_data, uint32_t channel,
				int status)
{
	const struct device *dev = user_data;
	struct pio_data *data = dev->data;

	ARG_UNUSED(dma_dev);
	ARG_UNUSED(channel);

	data->tx.dma_status = status;
	k_sem_give(&data->tx.done);
}

static int pio_get_capabilities(const struct device *dev, struct pulse_io_caps *caps)
{
	const struct pio_config *config = dev->config;
	uint32_t clk_hz = clock_get_hz(clk_sys);

	/*
	 * The tick limits follow from the 31-bit count. max_duration_ticks is the
	 * limit at the finest tick (one cycle per tick); at a coarser configured
	 * resolution the real limit shrinks by the cycles per tick. max_tick_ns is
	 * a resolution of 1 Hz. tx_max_streaming is the frame length that fits
	 * in every advertised mode: a CELL frame needs up to two words per
	 * cell, so (buf_words - 1) / 2 holds in both. It is the guaranteed
	 * value common to SYMBOL and CELL mode; SYMBOL mode accepts up to
	 * buf_words - 1 symbols (more fails with -ENOMEM).
	 */
	*caps = (struct pulse_io_caps){
		.tx_min_chunk_symbols = PIO_TX_FIFO_DEPTH,
		.tx_max_streaming = (config->tx_buf_words - 1U) / 2U,
		.modes = PULSE_IO_MODE_SYMBOL | PULSE_IO_MODE_CELL,
		.min_tick_ns = DIV_ROUND_UP(NSEC_PER_SEC, clk_hz),
		.max_tick_ns = NSEC_PER_SEC,
		.max_duration_ticks = PIO_TX_MAX_COUNT,
		.cell_duty_bits = 16,
		.tx_loop_max = 0,
		.tx_channel_mask = BIT(PIO_TX_CHANNEL),
		.num_channels = 1,
		.supports_tx = true,
	};

	return 0;
}

static int pio_channel_get(const struct device *dev, uint8_t channel_idx,
			   struct pulse_io_channel **chan)
{
	struct pio_data *data = dev->data;

	if (channel_idx == PIO_TX_CHANNEL) {
		if (!atomic_cas(&data->tx.in_use, 0, 1)) {
			return -EBUSY;
		}

		*chan = PULSE_IO_PIO_TX_HANDLE;

		return 0;
	}

	return -ENODEV;
}

static int pio_channel_release(const struct device *dev, struct pulse_io_channel *chan)
{
	struct pio_data *data = dev->data;

	if (tx_channel_valid(dev, chan)) {
		cancel_transmit(dev);

		k_mutex_lock(&data->tx.lock, K_FOREVER);
		data->tx.configured = false;
		k_mutex_unlock(&data->tx.lock);

		atomic_set(&data->tx.in_use, 0);

		return 0;
	}

	return -EINVAL;
}

/*
 * Cycles of a span of ticks, rounded once per span: (ticks * clk + res / 2) / res.
 * Rounding the tick length first would pile the error up (12.5 cycles per tick
 * at 10 MHz on a 125 MHz RP2040 would become 13 for every tick).
 */
static uint64_t ticks_to_cycles(uint32_t ticks, uint32_t clk_hz, uint32_t resolution_hz)
{
	return DIV_ROUND_CLOSEST((uint64_t)ticks * clk_hz, resolution_hz);
}

/* The loop count x for a span of cycles, or false if the program cannot time it. */
static bool cycles_to_count(uint64_t cycles, uint32_t *count)
{
	if ((cycles < PIO_TX_OVERHEAD_CYCLES) ||
	    ((cycles - PIO_TX_OVERHEAD_CYCLES) > PIO_TX_MAX_COUNT)) {
		return false;
	}

	*count = (uint32_t)(cycles - PIO_TX_OVERHEAD_CYCLES);

	return true;
}

static int pio_tx_channel_configure(const struct device *dev, const struct pulse_io_config *cfg)
{
	struct pio_data *data = dev->data;
	struct pio_tx_data *tx = &data->tx;
	uint32_t clk_hz = clock_get_hz(clk_sys);
	uint64_t period_cycles;
	int ret;

	if (((cfg->mode != PULSE_IO_MODE_SYMBOL) && (cfg->mode != PULSE_IO_MODE_CELL)) ||
	    (cfg->dir != PULSE_IO_DIR_TX) || cfg->carrier_en) {
		return -ENOTSUP;
	}

	/* A tick finer than one system clock cycle cannot be produced. */
	if ((cfg->resolution_hz == 0U) || (cfg->resolution_hz > clk_hz)) {
		LOG_ERR("resolution of %u Hz is out of range", cfg->resolution_hz);
		return -EINVAL;
	}

	k_mutex_lock(&tx->lock, K_FOREVER);

	period_cycles = ticks_to_cycles(cfg->cell_period_ticks, clk_hz, cfg->resolution_hz);

	if ((cfg->mode == PULSE_IO_MODE_CELL) &&
	    ((period_cycles < PIO_TX_OVERHEAD_CYCLES) || (period_cycles > PIO_TX_MAX_COUNT))) {
		LOG_ERR("cell period of %u ticks is out of range", cfg->cell_period_ticks);
		k_mutex_unlock(&tx->lock);
		return -EINVAL;
	}

	tx->resolution_hz = cfg->resolution_hz;
	tx->clk_hz = clk_hz;
	tx->period_cycles = (uint32_t)period_cycles;
	tx->cell_mode = (cfg->mode == PULSE_IO_MODE_CELL);
	tx->cell_period = cfg->cell_period_ticks;
	tx->idle_high = cfg->idle_high;
	ret = sm_restore_idle(dev);
	tx->configured = (ret == 0);

	k_mutex_unlock(&tx->lock);

	return ret;
}

static int pio_channel_configure(const struct device *dev, struct pulse_io_channel *chan,
				 const struct pulse_io_config *cfg)
{
	if (cfg == NULL) {
		return -EINVAL;
	}

	if (tx_channel_valid(dev, chan)) {
		return pio_tx_channel_configure(dev, cfg);
	}

	return -EINVAL;
}

/* word = (count << 1) | level */
static uint32_t make_word(uint32_t count, uint32_t level)
{
	return (count << 1) | level;
}

static int symbols_to_words(const struct pio_tx_data *data, uint32_t *buf,
			    const struct pulse_symbol *symbols, size_t count, size_t *words)
{
	for (size_t i = 0; i < count; i++) {
		uint32_t x;

		if ((symbols[i].duration == 0U) ||
		    !cycles_to_count(ticks_to_cycles(symbols[i].duration, data->clk_hz,
						     data->resolution_hz),
				     &x)) {
			return -EINVAL;
		}

		buf[i] = make_word(x, symbols[i].level);
	}

	*words = count;

	return 0;
}

/*
 * One cell is the high half (duty ticks) followed by the low half
 * (period - duty ticks), absolute levels; the level field is not used. The
 * high half is round(duty) cycles and the low half is round(period) minus
 * that, so every cell lasts exactly round(period) cycles whatever the
 * rounding of the halves. A half of length zero makes no word, and equal
 * levels from neighbouring cells are not merged. A non-empty half the program
 * cannot time makes the frame invalid.
 */
static int cells_to_words(const struct pio_tx_data *data, uint32_t *buf,
			  const struct pulse_cell *cells, size_t count, size_t *words)
{
	size_t n = 0;

	for (size_t i = 0; i < count; i++) {
		uint32_t duty = cells[i].duty;
		uint64_t high = 0;
		uint64_t low;
		uint32_t x;

		if (duty > data->cell_period) {
			return -EINVAL;
		}

		if (duty != 0U) {
			high = ticks_to_cycles(duty, data->clk_hz, data->resolution_hz);
			if (!cycles_to_count(high, &x)) {
				return -EINVAL;
			}
			buf[n++] = make_word(x, 1U);
		}

		low = (uint64_t)data->period_cycles - high;
		if (low != 0U) {
			if (!cycles_to_count(low, &x)) {
				return -EINVAL;
			}
			buf[n++] = make_word(x, 0U);
		}
	}

	*words = n;

	return 0;
}

static int pio_transmit_sync(const struct device *dev, struct pulse_io_channel *chan,
			     const struct pulse_io_tx_req *req, k_timeout_t timeout)
{
	const struct pio_config *config = dev->config;
	struct pio_data *pdata = dev->data;
	struct pio_tx_data *data = &pdata->tx;
	PIO pio = pio_rpi_pico_get_pio(config->piodev);
	k_timepoint_t deadline;
	k_spinlock_key_t key;
	uint32_t fast_polls = 0U;
	size_t words;
	bool canceled;
	int ret;

	if (!tx_channel_valid(dev, chan)) {
		return -EINVAL;
	}

	if (req->loop_count != 0U) {
		return -ENOTSUP;
	}

	if (req->count == 0U) {
		return -EINVAL;
	}

	/* One deadline for the lock wait and the frame wait. */
	deadline = sys_timepoint_calc(timeout);

	/*
	 * -EBUSY: the lock was not free before the deadline, because another frame
	 * is being sent or because configure/release holds it for a moment.
	 */
	if (k_mutex_lock(&data->lock, sys_timepoint_timeout(deadline)) != 0) {
		return -EBUSY;
	}

	if (!data->configured) {
		ret = -EINVAL;
		goto out;
	}

	/*
	 * The whole frame is converted and checked into the driver buffer before
	 * the DMA or the pin is touched, so a bad frame leaves the line alone.
	 * The pulse_symbol and pulse_cell bitfields are not copied.
	 */
	if (data->cell_mode) {
		/* Worst case two words per cell (high and low half), plus the terminator. */
		if (req->count > (config->tx_buf_words - 1U) / 2U) {
			ret = -ENOMEM;
			goto out;
		}

		ret = cells_to_words(data, config->tx_buf, req->cells, req->count, &words);
	} else {
		if (req->count > (config->tx_buf_words - 1U)) {
			ret = -ENOMEM;
			goto out;
		}

		ret = symbols_to_words(data, config->tx_buf, req->symbols, req->count, &words);
	}

	if (ret != 0) {
		goto out;
	}

	/* The terminator parks the line at idle if the FIFO runs dry. */
	config->tx_buf[words++] = data->idle_high ? 1U : 0U;

	struct dma_block_config block = {
		.source_address = (uintptr_t)config->tx_buf,
		.dest_address = (uintptr_t)&pio->txf[data->sm],
		.block_size = words * sizeof(uint32_t),
		.source_addr_adj = DMA_ADDR_ADJ_INCREMENT,
		.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE,
	};
	struct dma_config dma_cfg = {
		.dma_slot = RPI_PICO_DMA_DREQ_TO_SLOT(pio_get_dreq(pio, data->sm, true)),
		.channel_direction = MEMORY_TO_PERIPHERAL,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.source_burst_length = 1,
		.dest_burst_length = 1,
		.block_count = 1,
		.head_block = &block,
		.user_data = (void *)dev,
		.dma_callback = pio_tx_dma_callback,
	};

	ret = dma_config(config->tx_dma_dev, config->tx_dma_channel, &dma_cfg);
	if (ret < 0) {
		LOG_ERR("dma_config failed: %d", ret);
		goto out;
	}

	k_sem_reset(&data->done);
	data->dma_status = 0;

	key = k_spin_lock(&data->run_lock);
	data->running = true;
	data->canceled = false;
	k_spin_unlock(&data->run_lock, key);

	ret = dma_start(config->tx_dma_dev, config->tx_dma_channel);
	if (ret < 0) {
		LOG_ERR("dma_start failed: %d", ret);
		goto finish;
	}

	/* Step 1: the DMA has handed the last word to the FIFO, or stop() woke us. */
	ret = k_sem_take(&data->done, sys_timepoint_timeout(deadline));
	if (ret != 0) {
		ret = -ETIMEDOUT;
		goto finish;
	}

	if (is_canceled(data)) {
		ret = -ECANCELED;
		goto finish;
	}

	if (data->dma_status < 0) {
		LOG_ERR("dma error: %d", data->dma_status);
		ret = -EIO;
		goto finish;
	}

	/*
	 * Step 2: up to PIO_TX_FIFO_DEPTH words are still queued and the last
	 * symbol is still running. The frame is done once the FIFO is empty and
	 * the state machine sits in "out pins" with nothing left to shift. The
	 * sticky FDEBUG.TXSTALL flag is not used: it is also set while the
	 * state machine idles before the first word arrives, so it cannot tell
	 * the start of a frame from its end.
	 */
	while (true) {
		if (sm_is_done(pio, data->sm, data->offset)) {
			ret = 0;
			break;
		}

		if (is_canceled(data)) {
			ret = -ECANCELED;
			break;
		}

		if (sys_timepoint_expired(deadline)) {
			ret = -ETIMEDOUT;
			break;
		}

		if (fast_polls < PIO_TX_FAST_POLLS) {
			fast_polls++;
			k_busy_wait(1);
		} else {
			k_sleep(K_USEC(PIO_TX_SLOW_POLL_US));
		}
	}

finish:
	/*
	 * From running = false until sm_restore_idle() is done, stop() does nothing
	 * and returns 0: this frame is already being cleaned up.
	 */
	key = k_spin_lock(&data->run_lock);
	data->running = false;
	canceled = data->canceled;
	k_spin_unlock(&data->run_lock, key);

	if ((ret == 0) && canceled) {
		ret = -ECANCELED;
	}

	if ((ret != 0) && (sm_restore_idle(dev) != 0)) {
		ret = -EIO;
	}

out:
	k_mutex_unlock(&data->lock);

	return ret;
}

static int pio_receive_sync(const struct device *dev, struct pulse_io_channel *chan,
			    const struct pulse_io_rx_req *req, size_t *count, k_timeout_t timeout)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(chan);
	ARG_UNUSED(req);
	ARG_UNUSED(count);
	ARG_UNUSED(timeout);

	return -ENOTSUP;
}

static int pio_stop(const struct device *dev, struct pulse_io_channel *chan)
{
	if (tx_channel_valid(dev, chan)) {
		cancel_transmit(dev);

		return 0;
	}

	return -EINVAL;
}

static DEVICE_API(pulse_io, pio_api) = {
	.get_capabilities = pio_get_capabilities,
	.channel_get = pio_channel_get,
	.channel_release = pio_channel_release,
	.channel_configure = pio_channel_configure,
	.transmit_sync = pio_transmit_sync,
	.receive_sync = pio_receive_sync,
	.stop = pio_stop,
};

static int pio_init(const struct device *dev)
{
	const struct pio_config *config = dev->config;
	struct pio_data *data = dev->data;
	struct pio_tx_data *tx = &data->tx;
	PIO pio;
	size_t sm;
	int ret;

	if (!device_is_ready(config->piodev) || !device_is_ready(config->tx_dma_dev)) {
		LOG_ERR("%s: PIO or DMA device not ready", dev->name);
		return -ENODEV;
	}

	k_mutex_init(&tx->lock);
	k_sem_init(&tx->done, 0, 1);

	pio = pio_rpi_pico_get_pio(config->piodev);

	ret = pio_rpi_pico_allocate_sm(config->piodev, &sm);
	if (ret < 0) {
		LOG_ERR("%s: no free state machine", dev->name);
		return ret;
	}

	if (!pio_can_add_program(pio, RPI_PICO_PIO_GET_PROGRAM(pio_tx))) {
		LOG_ERR("%s: no room for the PIO program", dev->name);
		pio_sm_unclaim(pio, sm);
		return -EBUSY;
	}

	tx->sm = sm;
	tx->offset = pio_add_program(pio, RPI_PICO_PIO_GET_PROGRAM(pio_tx));

	tx->sm_config = pio_get_default_sm_config();
	sm_config_set_out_pins(&tx->sm_config, config->tx_pin, 1);
	/* Shift right (LSB first), autopull, 32 bit threshold. */
	sm_config_set_out_shift(&tx->sm_config, true, true, 32);
	sm_config_set_fifo_join(&tx->sm_config, PIO_FIFO_JOIN_TX);
	sm_config_set_clkdiv_int_frac(&tx->sm_config, 1, 0);
	sm_config_set_wrap(&tx->sm_config, tx->offset + RPI_PICO_PIO_GET_WRAP_TARGET(pio_tx),
			   tx->offset + RPI_PICO_PIO_GET_WRAP(pio_tx));

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		goto free_tx;
	}

	/* Level first, then the direction, so the pin never drives a stale level. */
	tx->idle_high = false;
	pio_sm_set_pins_with_mask64(pio, tx->sm, 0U, BIT64(config->tx_pin));
	pio_sm_set_pindirs_with_mask64(pio, tx->sm, BIT64(config->tx_pin), BIT64(config->tx_pin));
	hw_clear_bits(&pio->ctrl, 1U << tx->sm);
	if (sm_reset(pio, tx->sm, tx->offset, &tx->sm_config) != PICO_OK) {
		LOG_ERR("%s: invalid state machine configuration", dev->name);
		ret = -EINVAL;
		goto free_tx;
	}

	hw_set_bits(&pio->ctrl, 1U << tx->sm);

	return 0;

free_tx:
	pio_remove_program(pio, RPI_PICO_PIO_GET_PROGRAM(pio_tx), tx->offset);
	pio_sm_unclaim(pio, tx->sm);

	return ret;
}

#define PULSE_IO_PIO_DEFINE(inst)                                                                  \
	BUILD_ASSERT(DT_INST_DMAS_HAS_NAME(inst, tx), "dma-names must contain \"tx\"");            \
	BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(DT_DMAS_CTLR_BY_NAME(DT_DRV_INST(inst), tx)),         \
		     "the DMA controller named by dmas must be enabled");                          \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
	static uint32_t pio_tx_buf_##inst[CONFIG_PULSE_IO_RPI_PICO_PIO_BUF_WORDS];                 \
	static const struct pio_config pio_config_##inst = {                                       \
		.piodev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                     \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
		.tx_dma_dev = DEVICE_DT_GET(DT_DMAS_CTLR_BY_NAME(DT_DRV_INST(inst), tx)),          \
		.tx_buf = pio_tx_buf_##inst,                                                       \
		.tx_buf_words = CONFIG_PULSE_IO_RPI_PICO_PIO_BUF_WORDS,                            \
		.tx_dma_channel = DT_INST_DMAS_CELL_BY_NAME(inst, tx, channel),                    \
		.tx_pin = DT_INST_RPI_PICO_PIO_PIN_BY_NAME(inst, default, 0, pulse_pins, 0),       \
	};                                                                                         \
	static struct pio_data pio_data_##inst;                                                    \
	DEVICE_DT_INST_DEFINE(inst, pio_init, NULL, &pio_data_##inst, &pio_config_##inst,          \
			      POST_KERNEL, CONFIG_PULSE_IO_INIT_PRIORITY, &pio_api);

DT_INST_FOREACH_STATUS_OKAY(PULSE_IO_PIO_DEFINE)
