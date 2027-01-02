/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Pulse IO backend on Raspberry Pi RP2040/RP2350 PIO state machines.
 *
 * One devicetree node is one device with up to two channels, SYMBOL mode (and
 * CELL mode on TX), each on its own state machine of the parent PIO block:
 *
 *   channel 0  TX, always present
 *   channel 1  RX, present when the "default" pinctrl state has a group named
 *              "rx_pins" and dma-names has "rx"
 *
 * Transmit: every symbol (or every non-empty half of a cell) becomes one 32-bit
 * word for the PIO TX FIFO:
 *
 *   bit 0       line level
 *   bits 31..1  loop count x
 *
 * and the PIO program holds the level for x + PIO_TX_OVERHEAD_CYCLES system
 * clock cycles. A DMA channel moves the words into the FIFO.
 *
 * Receive: a PIO program measures the time between two edges in loops of two
 * system clock cycles and pushes one 32-bit word per segment. A DMA channel moves
 * the words into an internal ring buffer without stopping; the receiving thread
 * follows its write position and converts the words to symbols as they come, so
 * a frame may be longer than the ring (the thread must not fall a whole ring behind).
 *
 * The two channels have separate state and locks and may be used from different
 * threads at the same time. They share the PIO CTRL register (enable bits of all
 * state machines of the block), which is written only through its atomic set and
 * clear aliases, so neither channel can undo a change of the other.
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
#include <hardware/dma.h>
#include <hardware/pio.h>

LOG_MODULE_REGISTER(pulse_io_rpi_pico_pio, CONFIG_PULSE_IO_LOG_LEVEL);

#define PULSE_IO_PIO_TX_HANDLE ((struct pulse_io_channel *)1)
#define PULSE_IO_PIO_RX_HANDLE ((struct pulse_io_channel *)2)

#define PIO_TX_CHANNEL 0U
#define PIO_RX_CHANNEL 1U

/* The longest symbol duration the pulse_symbol bit field can hold. */
#define PIO_MAX_DURATION_TICKS BIT_MASK(31)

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

/*
 * The receive program. The driver puts the threshold y into the TX FIFO of the
 * state machine before it starts; the program then measures the time between
 * edges of the RX pin (IN base and JMP_PIN both are that pin) and pushes
 * one word per segment into the RX FIFO.
 *
 *    0: pull block          0x80a0  OSR = y
 *    1: mov y, osr          0xa047
 *    2: jmp pin, 6          0x00c6  line high: start_hi
 *    3: in null, 32         0x4060  header word 0: the line was low
 *    4: wait 1 pin 0        0x20a0  first rising edge, not recorded
 *    5: jmp 13              0x000d  to hi_seg
 *    6: in y, 32            0x4040  start_hi, header word y (not 0): line was high
 *    7: wait 0 pin 0 [3]    0x2320  first falling edge, not recorded
 *    8: mov x, y            0xa022  lo_seg
 *    9: jmp pin, 12         0x00cc  lo: high again, the low segment is over
 *   10: jmp x--, 9          0x0049
 *   11: jmp 20              0x0014  y + 1 loops without an edge: frame over
 *   12: in x, 32            0x4020  lo_end, autopush x
 *   13: mov x, y            0xa022  hi_seg
 *   14: jmp pin, 16         0x00d0  hi: line is high
 *   15: jmp 18              0x0012  low: the high segment is over
 *   16: jmp x--, 14         0x004e  hi_cont
 *   17: jmp 20              0x0014  y + 1 loops without an edge: frame over
 *   18: in x, 32            0x4020  hi_end, autopush x
 *   19: jmp 8               0x0008
 *   20: mov x, status       0xa025  idle: x = all ones if the RX FIFO is not full
 *   21: jmp !x, 20          0x0034  wait until it has room for the end mark
 *   22: mov isr, ~null      0xa0cb  the end mark
 *   23: push block          0x8020  then wraps to "pull block" and waits there
 *
 * Words: the first is the header (0: the line was low, so the first segment is
 * high; not 0: the line was high, so the first segment is low), then one word
 * per segment with the value x left in the counter when its closing edge was
 * seen, and last the end mark PIO_RX_END_MARK.
 *
 * Cycles. A count loop is two cycles (jmp pin, jmp x--). All cycle numbers
 * count from the cycle in which the edge that opens the segment was seen (the
 * "jmp pin" or "wait" that detected it) to the cycle that sees the closing edge;
 * the input synchronizer delay is the same for both and cancels.
 *
 *   high segment, entered from lo_end    jmp pin taken (cycle 0) -> in x (1) ->
 *       mov x, y (2) -> first jmp pin of "hi" (3)             = 3 + 2 * k
 *   low segment, entered from hi_end     jmp pin not taken (0) -> jmp 18 (1) ->
 *       in x (2) -> jmp 8 (3) -> mov x, y (4) -> first jmp pin of "lo" (5)
 *                                                             = 5 + 2 * k
 *   first segment, line was low          wait completes (0) -> jmp 13 (1) ->
 *       mov x, y (2) -> first jmp pin (3)                     = 3 + 2 * k
 *   first segment, line was high         wait completes (0), delay 3 (1..3) ->
 *       mov x, y (4) -> first jmp pin (5)                     = 5 + 2 * k
 *
 * so the first segment has the same overhead as the others of its level. k is
 * the number of loops before the one that saw the edge, k = y - x with x the
 * pushed word. The longest k is y (x = 0); one loop later "jmp x--" falls
 * through to the end mark. The overheads are 3 for a high and 5 for a low
 * segment. Autopush is taken to add no cycle while the RX FIFO has room, as for
 * autopull in the transmit program; measurement confirms it.
 *
 * Segments shorter than the overhead cannot be told from the overhead: the
 * measured length of a high segment is at least 3 and of a low one at least 5
 * cycles, and a pulse shorter than the instructions between two loops
 * (about 2 cycles) can be missed altogether.
 *
 * End mark and threshold. x runs from y down to 0, so a segment word is at most
 * y. The end mark is all ones, which no word can be as long as y < UINT32_MAX
 * (PIO_RX_MAX_COUNT). A high segment of up to 2 * y + 3 cycles and a low one of
 * up to 2 * y + 5 cycles is recorded (the overheads above plus 2 * y); a longer
 * one ends the frame. configure() takes y = (threshold cycles - 3) / 2, so
 * every segment shorter than the threshold is recorded at both levels (the
 * high limit is the threshold itself or one less, the low limit two more).
 * y is at least 1, so the header of a high start (y) is never 0.
 *
 * The end mark is pushed only when the RX FIFO has room (lines 20 and 21,
 * "mov x, status" with STATUS_SEL = RX FIFO level below 4), so that push never
 * stalls: FDEBUG.RXSTALL of the state machine then means the FIFO was full at
 * an "in x, 32" or a header "in", that is a word of the frame was late and the
 * measurement of that segment is wrong (receive_sync() returns -EIO).
 */
RPI_PICO_PIO_DEFINE_PROGRAM(pio_rx, 0, 23, 0x80a0, 0xa047, 0x00c6, 0x4060, 0x20a0, 0x000d, 0x4040,
			    0x2320, 0xa022, 0x00cc, 0x0049, 0x0014, 0x4020, 0xa022, 0x00d0, 0x0012,
			    0x004e, 0x0014, 0x4020, 0x0008, 0xa025, 0x0034, 0xa0cb, 0x8020);

#define PIO_RX_END_MARK             UINT32_MAX
#define PIO_RX_MAX_COUNT            (UINT32_MAX - 1U)
#define PIO_RX_HIGH_OVERHEAD        3U
#define PIO_RX_LOW_OVERHEAD         5U
#define PIO_RX_THRESHOLD_BIAS       3U
#define PIO_RX_MIN_COUNT            1U
#define PIO_RX_FIFO_DEPTH           4U
/* The longest threshold in cycles that configure() takes: y = PIO_RX_MAX_COUNT. */
#define PIO_RX_MAX_THRESHOLD_CYCLES ((2ULL * PIO_RX_MAX_COUNT) + PIO_RX_THRESHOLD_BIAS)

/*
 * Frame end polling. The state machine writes the end mark as the last word of
 * the frame; the poll looks for it in the DMA ring. Before the first segment
 * has come in (the header word only) a wait for the first edge is no hurry.
 * These are timeouts of k_sem_take(), so the real wait is longer: with
 * CONFIG_SYS_CLOCK_TICKS_PER_SEC=10000 (100 us per tick) the timeout rounds up to
 * whole ticks and a tick more, so PIO_RX_POLL_US is about 100 to 200 us and
 * PIO_RX_IDLE_POLL_US about 1.1 ms. The ring must hold the words that come in
 * between two looks, see PULSE_IO_RPI_PICO_PIO_RX_BUF_WORDS.
 */
#define PIO_RX_IDLE_POLL_US 1000U
#define PIO_RX_POLL_US      50U

/* After the state machine is stopped the DMA gets this long to move the FIFO. */
#define PIO_RX_DRAIN_US 20U

/*
 * The receive buffer is a DMA write ring: power of two words, aligned to its own
 * size in bytes, at most 2^15 bytes (the ring size field of the DMA channel).
 */
#define PIO_RX_RING_WORDS CONFIG_PULSE_IO_RPI_PICO_PIO_RX_BUF_WORDS
#define PIO_RX_RING_BYTES (PIO_RX_RING_WORDS * sizeof(uint32_t))
#define PIO_RX_RING_BITS  LOG2(PIO_RX_RING_BYTES)

BUILD_ASSERT(IS_POWER_OF_TWO(PIO_RX_RING_WORDS),
	     "PULSE_IO_RPI_PICO_PIO_RX_BUF_WORDS must be a power of two");
BUILD_ASSERT(PIO_RX_RING_BYTES <= 32768U, "the DMA ring is at most 2^15 bytes");

/*
 * The transfer count of the receive DMA: the largest finite one, so that the
 * channel does not stop during any practical receive (receive_sync() fails with
 * -EIO once the count is spent). RP2040: 32 bits. RP2350: 28 bits with
 * the mode field in [31:28] left 0 (normal mode, the count decrements; ENDLESS
 * mode would not).
 */
#if defined(CONFIG_SOC_SERIES_RP2040)
#define PIO_RX_DMA_COUNT      UINT32_MAX
#define PIO_RX_DMA_COUNT_MASK UINT32_MAX
#else
#define PIO_RX_DMA_COUNT      DMA_CH0_TRANS_COUNT_COUNT_BITS
#define PIO_RX_DMA_COUNT_MASK DMA_CH0_TRANS_COUNT_COUNT_BITS
#endif

#define PIO_RX_DMA_ERROR_BITS                                                                      \
	(DMA_CH0_CTRL_TRIG_AHB_ERROR_BITS | DMA_CH0_CTRL_TRIG_READ_ERROR_BITS |                    \
	 DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS)

struct pio_config {
	const struct device *piodev;
	const struct pinctrl_dev_config *pcfg;
	const struct device *tx_dma_dev;
	uint32_t *tx_buf;
	size_t tx_buf_words;
	uint32_t tx_dma_channel;
	uint8_t tx_pin;
	bool has_rx;
	const struct device *rx_dma_dev;
	uint32_t *rx_buf;
	uint32_t rx_dma_channel;
	uint8_t rx_pin;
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

struct pio_rx_data {
	struct k_mutex lock;
	struct k_sem done;
	struct k_spinlock run_lock;
	pio_sm_config sm_config;
	atomic_t in_use;
	bool running;
	bool canceled;
	/* channel_release() is waiting for the lock: a receive must not start. */
	bool releasing;
	bool configured;
	uint32_t resolution_hz;
	uint32_t clk_hz;
	uint32_t filter_ticks;
	/* The start value y of the loop counter, see the program. */
	uint32_t count_max;
	uint32_t offset;
	size_t sm;
};

struct pio_data {
	struct pio_tx_data tx;
	struct pio_rx_data rx;
};

static bool tx_channel_valid(const struct device *dev, struct pulse_io_channel *chan)
{
	struct pio_data *data = dev->data;

	return (chan == PULSE_IO_PIO_TX_HANDLE) && (atomic_get(&data->tx.in_use) != 0);
}

static bool rx_channel_valid(const struct device *dev, struct pulse_io_channel *chan)
{
	const struct pio_config *config = dev->config;
	struct pio_data *data = dev->data;

	return config->has_rx && (chan == PULSE_IO_PIO_RX_HANDLE) &&
	       (atomic_get(&data->rx.in_use) != 0);
}

static bool is_canceled(struct pio_tx_data *data)
{
	k_spinlock_key_t key = k_spin_lock(&data->run_lock);
	bool canceled = data->canceled;

	k_spin_unlock(&data->run_lock, key);

	return canceled;
}

static bool rx_is_canceled(struct pio_rx_data *data)
{
	k_spinlock_key_t key = k_spin_lock(&data->run_lock);
	bool canceled = data->canceled;

	k_spin_unlock(&data->run_lock, key);

	return canceled;
}

static void rx_set_releasing(struct pio_rx_data *data, bool releasing)
{
	k_spinlock_key_t key = k_spin_lock(&data->run_lock);

	data->releasing = releasing;
	k_spin_unlock(&data->run_lock, key);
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
 * of another channel or instance landing inside it would be undone. The caller disables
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

/*
 * Cut a running receive: the state machine is stopped when this returns. The
 * receiving thread is woken and collects what has come in, stops the DMA and
 * converts it.
 */
static void cancel_receive(const struct device *dev)
{
	const struct pio_config *config = dev->config;
	struct pio_data *data = dev->data;
	struct pio_rx_data *rx = &data->rx;
	PIO pio = pio_rpi_pico_get_pio(config->piodev);
	k_spinlock_key_t key = k_spin_lock(&rx->run_lock);

	if (rx->running) {
		rx->canceled = true;
		hw_clear_bits(&pio->ctrl, 1U << rx->sm);
		k_sem_give(&rx->done);
	}

	k_spin_unlock(&rx->run_lock, key);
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

	if (config->has_rx) {
		/*
		 * The idle threshold and the glitch filter are in ticks of the
		 * configured resolution, while the state machine counts cycles
		 * (2 * y + 3 or 5 of them, y up to PIO_RX_MAX_COUNT). Like
		 * max_duration_ticks of the transmitter these are the limits at
		 * the finest tick, one cycle per tick, bounded by the 31 bits of a
		 * symbol duration. At a coarser resolution the real limit shrinks by
		 * the cycles per tick (about 57 s of the counter whatever the
		 * resolution) and configure() fails with -EINVAL beyond it. The filter
		 * is applied in software to converted durations and has the same
		 * limit for simplicity.
		 */
		caps->supports_rx = true;
		caps->num_channels = 2;
		caps->rx_channel_mask = BIT(PIO_RX_CHANNEL);
		caps->rx_idle_threshold_max = PIO_MAX_DURATION_TICKS;
		caps->rx_filter_max_ticks = PIO_MAX_DURATION_TICKS;
		/* The DMA writes into a ring and the receiving thread follows it. */
		caps->rx_dma_buffered = true;
		caps->rx_streaming = true;
	}

	return 0;
}

static int pio_channel_get(const struct device *dev, uint8_t channel_idx,
			   struct pulse_io_channel **chan)
{
	const struct pio_config *config = dev->config;
	struct pio_data *data = dev->data;

	if (channel_idx == PIO_TX_CHANNEL) {
		if (!atomic_cas(&data->tx.in_use, 0, 1)) {
			return -EBUSY;
		}

		*chan = PULSE_IO_PIO_TX_HANDLE;

		return 0;
	}

	if ((channel_idx != PIO_RX_CHANNEL) || !config->has_rx) {
		return -ENODEV;
	}

	if (!atomic_cas(&data->rx.in_use, 0, 1)) {
		return -EBUSY;
	}

	*chan = PULSE_IO_PIO_RX_HANDLE;

	return 0;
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

	if (rx_channel_valid(dev, chan)) {
		/*
		 * A receive that holds the lock but is not running yet is not seen
		 * by cancel_receive(). It may wait for an edge forever, so it is
		 * told not to start.
		 */
		rx_set_releasing(&data->rx, true);
		cancel_receive(dev);

		k_mutex_lock(&data->rx.lock, K_FOREVER);
		data->rx.configured = false;
		rx_set_releasing(&data->rx, false);
		k_mutex_unlock(&data->rx.lock);

		atomic_set(&data->rx.in_use, 0);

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

/* Ticks of a span of cycles, rounded once per span, at most a symbol can hold. */
static uint32_t cycles_to_ticks(uint64_t cycles, uint32_t clk_hz, uint32_t resolution_hz)
{
	uint64_t ticks = DIV_ROUND_CLOSEST(cycles * resolution_hz, clk_hz);

	return (uint32_t)MIN(ticks, (uint64_t)PIO_MAX_DURATION_TICKS);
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

/*
 * The longest threshold the receive program can time at this resolution, in
 * cycles: the 32-bit counter, and the 31 bits of a symbol duration for the
 * longest segment (threshold in cycles, converted to ticks).
 */
static uint64_t rx_max_threshold_cycles(uint32_t clk_hz, uint32_t resolution_hz)
{
	uint64_t duration_cycles = ((uint64_t)PIO_MAX_DURATION_TICKS * clk_hz) / resolution_hz;

	return MIN(PIO_RX_MAX_THRESHOLD_CYCLES, duration_cycles);
}

static int pio_rx_channel_configure(const struct device *dev, const struct pulse_io_config *cfg)
{
	struct pio_data *data = dev->data;
	struct pio_rx_data *rx = &data->rx;
	uint32_t clk_hz = clock_get_hz(clk_sys);
	uint64_t max_cycles;
	uint64_t cycles;

	if ((cfg->mode != PULSE_IO_MODE_SYMBOL) || (cfg->dir != PULSE_IO_DIR_RX) ||
	    cfg->rx_carrier_demod) {
		return -ENOTSUP;
	}

	if ((cfg->resolution_hz == 0U) || (cfg->resolution_hz > clk_hz)) {
		LOG_ERR("resolution of %u Hz is out of range", cfg->resolution_hz);
		return -EINVAL;
	}

	if (cfg->rx_filter_ticks > PIO_MAX_DURATION_TICKS) {
		LOG_ERR("filter of %u ticks is out of range", cfg->rx_filter_ticks);
		return -EINVAL;
	}

	max_cycles = rx_max_threshold_cycles(clk_hz, cfg->resolution_hz);
	if (cfg->rx_idle_threshold_ticks == 0U) {
		cycles = max_cycles;
	} else {
		cycles = ticks_to_cycles(cfg->rx_idle_threshold_ticks, clk_hz, cfg->resolution_hz);
	}

	if (cycles > max_cycles) {
		LOG_ERR("idle threshold of %u ticks is out of range", cfg->rx_idle_threshold_ticks);
		return -EINVAL;
	}

	k_mutex_lock(&rx->lock, K_FOREVER);

	rx->resolution_hz = cfg->resolution_hz;
	rx->clk_hz = clk_hz;
	rx->filter_ticks = cfg->rx_filter_ticks;
	/* y = (cycles - 3) / 2, at least 1, see the program for what that records. */
	rx->count_max = (cycles > (PIO_RX_THRESHOLD_BIAS + 2U * PIO_RX_MIN_COUNT))
				? (uint32_t)((cycles - PIO_RX_THRESHOLD_BIAS) / 2U)
				: PIO_RX_MIN_COUNT;
	rx->configured = true;

	k_mutex_unlock(&rx->lock);

	return 0;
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

	if (rx_channel_valid(dev, chan)) {
		return pio_rx_channel_configure(dev, cfg);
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

/*
 * Receive DMA. The channel is programmed with the SDK, not with dma_config() and
 * dma_start() of the Zephyr driver: those have no ring and dma_start() rewrites
 * CTRL from saved state. It writes the RX FIFO words into rx_buf as a ring of
 * PIO_RX_RING_WORDS words and has the largest finite transfer count, see
 * PIO_RX_DMA_COUNT. Stopping goes through dma_halt() (dma_stop + wait).
 */
static void rx_dma_ring_start(const struct pio_config *config, PIO pio, uint sm)
{
	dma_channel_config c = dma_channel_get_default_config(config->rx_dma_channel);

	channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
	channel_config_set_read_increment(&c, false);
	channel_config_set_write_increment(&c, true);
	channel_config_set_dreq(&c, pio_get_dreq(pio, sm, false));
	channel_config_set_ring(&c, true, PIO_RX_RING_BITS);
	/* High priority: the 4 word RX FIFO must not wait for the bus. */
	channel_config_set_high_priority(&c, true);
	channel_config_set_irq_quiet(&c, true);

	dma_channel_configure(config->rx_dma_channel, &c, config->rx_buf, &pio->rxf[sm],
			      dma_encode_transfer_count(PIO_RX_DMA_COUNT), true);
}

/*
 * Words the DMA has written since rx_dma_ring_start(), counted without wrapping:
 * the start count minus what TRANS_COUNT has left. The register may count down
 * before the last write has landed in memory, so the reader waits a moment after
 * reading it, see rx_stream_poll().
 */
static uint32_t rx_dma_words_total(const struct pio_config *config)
{
	uint32_t left =
		dma_channel_hw_addr(config->rx_dma_channel)->transfer_count & PIO_RX_DMA_COUNT_MASK;

	return PIO_RX_DMA_COUNT - left;
}

/*
 * A bus error of the receive DMA. The flags are sticky; the dma_stop() in
 * dma_halt() clears them before every receive.
 */
static bool rx_dma_error(const struct pio_config *config)
{
	return (dma_channel_hw_addr(config->rx_dma_channel)->ctrl_trig & PIO_RX_DMA_ERROR_BITS) !=
	       0U;
}

/*
 * After the state machine is stopped: give the DMA a moment to move what is in
 * the FIFO, read how many words the ring has had in all into *total, then stop
 * the DMA. The count is read before the stop, not after: an abort clears
 * TRANS_COUNT (RP2350 datasheet, 12.6.8.3 "Channel abort"), so after it the
 * count is no longer the position. With the state machine stopped and the FIFO
 * empty the DMA has nothing more to move, so the count read is final. The
 * result is -EIO if the FIFO did not drain, the DMA channel did not stop or it
 * had a bus error.
 */
static int rx_collect(const struct device *dev, uint32_t *total)
{
	const struct pio_config *config = dev->config;
	struct pio_data *data = dev->data;
	PIO pio = pio_rpi_pico_get_pio(config->piodev);
	bool drained;
	bool bus_error;
	int ret;

	hw_clear_bits(&pio->ctrl, 1U << data->rx.sm);

	for (uint32_t i = 0; (i < PIO_RX_DRAIN_US) && !pio_sm_is_rx_fifo_empty(pio, data->rx.sm);
	     i++) {
		k_busy_wait(1);
	}

	drained = pio_sm_is_rx_fifo_empty(pio, data->rx.sm);
	/* As in rx_stream_poll(): the last write may land just after the count. */
	k_busy_wait(1);
	*total = rx_dma_words_total(config);
	bus_error = rx_dma_error(config);

	ret = dma_halt(config->rx_dma_dev, config->rx_dma_channel);

	if (!drained) {
		LOG_ERR("RX FIFO did not drain");
		ret = -EIO;
	}

	if (bus_error) {
		LOG_ERR("DMA bus error");
		ret = -EIO;
	}

	return ret;
}

static void rx_add_ticks(struct pulse_symbol *symbol, uint32_t ticks)
{
	symbol->duration =
		MIN((uint64_t)symbol->duration + ticks, (uint64_t)PIO_MAX_DURATION_TICKS);
}

/*
 * The state of a receive: the position in the ring and the conversion of the
 * words into symbols, which goes on from one chunk of words to the next. The
 * last symbol is still open (a glitch or a segment of the same level is added to
 * it), and it is the one in the user buffer, so nothing else has to be kept.
 */
struct rx_stream {
	struct pulse_symbol *out;
	size_t capacity;
	/* Symbols written to out. */
	size_t nout;
	/* Words taken from the ring in all (not wrapped). */
	uint32_t consumed;
	/* Level of the next segment. */
	uint32_t level;
	bool header_seen;
	/* A further symbol did not fit: the rest of the frame is read and dropped. */
	bool overflow;
};

/*
 * Turn one word into symbols. The first word is the header, the rest are
 * segments. Each segment is round(cycles * resolution / clk) ticks, the cycles
 * being the level's overhead plus two per loop, see the program. A segment of 0
 * ticks or fewer than rx_filter_ticks is a glitch: it is added to the symbol
 * before it, which also takes the segment after it, as that has the same level.
 * A glitch with no symbol before it (the first segment) is dropped, the frame
 * starts at its end. Levels alternate, starting from the header.
 *
 * Returns -EIO for a word the program cannot have written, 0 otherwise.
 */
static int rx_stream_word(const struct pio_rx_data *rx, struct rx_stream *s, uint32_t x)
{
	uint64_t cycles;
	uint32_t ticks;
	uint32_t level;

	if (!s->header_seen) {
		s->header_seen = true;
		s->level = (x == 0U) ? 1U : 0U;

		return 0;
	}

	if (s->overflow) {
		return 0;
	}

	if (x > rx->count_max) {
		return -EIO;
	}

	level = s->level;
	s->level ^= 1U;

	cycles = (level != 0U ? PIO_RX_HIGH_OVERHEAD : PIO_RX_LOW_OVERHEAD) +
		 2ULL * (rx->count_max - x);
	ticks = cycles_to_ticks(cycles, rx->clk_hz, rx->resolution_hz);

	if ((ticks == 0U) || (ticks < rx->filter_ticks)) {
		if (s->nout > 0U) {
			rx_add_ticks(&s->out[s->nout - 1U], ticks);
		}

		return 0;
	}

	if ((s->nout > 0U) && (s->out[s->nout - 1U].level == level)) {
		rx_add_ticks(&s->out[s->nout - 1U], ticks);

		return 0;
	}

	if (s->nout == s->capacity) {
		s->overflow = true;

		return 0;
	}

	s->out[s->nout].duration = ticks;
	s->out[s->nout].level = level;
	s->nout++;

	return 0;
}

/*
 * Take the words s->consumed .. total - 1 out of the ring and convert them. The
 * caller has checked that the ring has not lapped them. Returns 1 if the end
 * mark was among them (it is the last word of a frame; it is not converted),
 * 0 if not, -EIO for a bad word.
 */
static int rx_stream_feed(const struct pio_config *config, const struct pio_rx_data *rx,
			  struct rx_stream *s, uint32_t total)
{
	const volatile uint32_t *ring = config->rx_buf;

	while (s->consumed != total) {
		uint32_t w = ring[s->consumed % PIO_RX_RING_WORDS];
		int ret;

		s->consumed++;

		if (w == PIO_RX_END_MARK) {
			return 1;
		}

		ret = rx_stream_word(rx, s, w);
		if (ret != 0) {
			LOG_ERR("word 0x%08x cannot be a segment length", w);

			return ret;
		}
	}

	return 0;
}

/* The ring overwrote words that have not been read: total - consumed words did not fit. */
static bool rx_ring_lapped(uint32_t total, uint32_t consumed)
{
	return (total - consumed) > PIO_RX_RING_WORDS;
}

/*
 * One look at the ring from the receiving thread: what the DMA has written
 * since the last one is converted. *total is the DMA position seen. Returns 1
 * for the end mark, 0 for nothing more yet, -EIO for a lap of the ring, a bus
 * error, a spent DMA count or a bad word.
 */
static int rx_stream_poll(const struct pio_config *config, const struct pio_rx_data *rx,
			  struct rx_stream *s, uint32_t *total)
{
	uint32_t first = s->consumed;
	uint32_t t = rx_dma_words_total(config);
	int ret;

	*total = t;

	if (t == PIO_RX_DMA_COUNT) {
		LOG_ERR("RX DMA transfer count is spent");

		return -EIO;
	}

	if (rx_dma_error(config)) {
		LOG_ERR("RX DMA bus error");

		return -EIO;
	}

	if (rx_ring_lapped(t, first)) {
		LOG_ERR("RX ring overrun: %u words behind, the ring has %u", t - first,
			(uint32_t)PIO_RX_RING_WORDS);

		return -EIO;
	}

	if (t == first) {
		return 0;
	}

	/*
	 * Assumption: TRANS_COUNT may count down a little before the write of
	 * that word is visible in memory. A microsecond is far longer than the
	 * write. Words written during the wait are not read this round.
	 */
	k_busy_wait(1);

	ret = rx_stream_feed(config, rx, s, t);

	/* Words must not have been overwritten while they were being read. */
	if (rx_ring_lapped(rx_dma_words_total(config), first)) {
		LOG_ERR("RX ring overrun while reading");

		return -EIO;
	}

	return ret;
}

static int pio_receive_sync(const struct device *dev, struct pulse_io_channel *chan,
			    const struct pulse_io_rx_req *req, size_t *count, k_timeout_t timeout)
{
	const struct pio_config *config = dev->config;
	struct pio_data *pdata = dev->data;
	struct pio_rx_data *data = &pdata->rx;
	PIO pio = pio_rpi_pico_get_pio(config->piodev);
	struct rx_stream stream = {0};
	k_timepoint_t deadline;
	k_spinlock_key_t key;
	uint32_t total = 0;
	bool canceled;
	int ret;

	if (!config->has_rx) {
		return -ENOTSUP;
	}

	if (!rx_channel_valid(dev, chan) || (req == NULL) || (count == NULL) ||
	    (req->symbols == NULL) || (req->capacity == 0U)) {
		return -EINVAL;
	}

	stream.out = req->symbols;
	stream.capacity = req->capacity;

	deadline = sys_timepoint_calc(timeout);

	if (k_mutex_lock(&data->lock, sys_timepoint_timeout(deadline)) != 0) {
		return -EBUSY;
	}

	if (!data->configured) {
		ret = -EINVAL;
		goto out;
	}

	/*
	 * Stopped state machine and DMA, empty FIFOs, the threshold in the TX FIFO
	 * for "pull". The ring is not cleared: only words written since the start
	 * are ever read.
	 */
	hw_clear_bits(&pio->ctrl, 1U << data->sm);
	ret = dma_halt(config->rx_dma_dev, config->rx_dma_channel);
	if (ret != 0) {
		goto out;
	}

	if (sm_reset(pio, data->sm, data->offset, &data->sm_config) != PICO_OK) {
		ret = -EIO;
		goto out;
	}

	pio_sm_put(pio, data->sm, data->count_max);

	k_sem_reset(&data->done);
	rx_dma_ring_start(config, pio, data->sm);

	/*
	 * Start the state machine. stop() clears the enable bit under run_lock too, so
	 * it cannot be undone by a start that comes after it. While the channel is
	 * being released the receive is canceled before it starts.
	 */
	key = k_spin_lock(&data->run_lock);
	data->running = true;
	data->canceled = data->releasing;
	if (!data->canceled) {
		hw_set_bits(&pio->ctrl, 1U << data->sm);
	}
	k_spin_unlock(&data->run_lock, key);

	/*
	 * Follow the DMA until the end mark (the last word the state machine
	 * writes), stop() or the deadline. Words are converted as they come.
	 */
	while (true) {
		ret = rx_stream_poll(config, data, &stream, &total);
		if (ret == 1) {
			ret = 0;
			break;
		}

		if (ret != 0) {
			break;
		}

		if (rx_is_canceled(data)) {
			ret = -ECANCELED;
			break;
		}

		if (sys_timepoint_expired(deadline)) {
			ret = -ETIMEDOUT;
			break;
		}

		(void)k_sem_take(&data->done,
				 K_USEC((total > 1U) ? PIO_RX_POLL_US : PIO_RX_IDLE_POLL_US));
	}

	key = k_spin_lock(&data->run_lock);
	data->running = false;
	canceled = data->canceled;
	k_spin_unlock(&data->run_lock, key);

	if ((ret == 0) && canceled) {
		ret = -ECANCELED;
	}

	if (rx_collect(dev, &total) != 0) {
		ret = -EIO;
	}

	/*
	 * A stall of the state machine on a full RX FIFO (sticky since
	 * sm_reset() cleared it) means a word of the frame, so a segment
	 * length, was late: the DMA never stops, so the FIFO only fills if it
	 * is too slow. The end mark cannot stall, see the program.
	 */
	if (((ret == 0) || (ret == -ECANCELED)) &&
	    ((pio->fdebug & BIT(PIO_FDEBUG_RXSTALL_LSB + data->sm)) != 0U)) {
		LOG_ERR("RX FIFO overrun: a segment length is wrong");
		ret = -EIO;
	}

	if ((ret == -ETIMEDOUT) || (ret == -EIO)) {
		goto out;
	}

	/*
	 * Stopped by stop(): the words that came in since the last look, among
	 * them possibly the end mark. After an end mark there is nothing more.
	 */
	if (ret == -ECANCELED) {
		if (rx_ring_lapped(total, stream.consumed)) {
			LOG_ERR("RX ring overrun");
			ret = -EIO;
			goto out;
		}

		if (rx_stream_feed(config, data, &stream, total) < 0) {
			ret = -EIO;
			goto out;
		}
	}

	*count = stream.nout;

	if (stream.overflow && (ret == 0)) {
		ret = -ENOMEM;
	}

out:
	k_mutex_unlock(&data->lock);

	return ret;
}

static int pio_stop(const struct device *dev, struct pulse_io_channel *chan)
{
	if (tx_channel_valid(dev, chan)) {
		cancel_transmit(dev);

		return 0;
	}

	if (rx_channel_valid(dev, chan)) {
		cancel_receive(dev);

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

static int pio_rx_init(const struct device *dev)
{
	const struct pio_config *config = dev->config;
	struct pio_data *data = dev->data;
	struct pio_rx_data *rx = &data->rx;
	PIO pio = pio_rpi_pico_get_pio(config->piodev);
	size_t sm;
	int ret;

	if (!device_is_ready(config->rx_dma_dev)) {
		LOG_ERR("%s: RX DMA device not ready", dev->name);
		return -ENODEV;
	}

	k_mutex_init(&rx->lock);
	k_sem_init(&rx->done, 0, 1);

	ret = pio_rpi_pico_allocate_sm(config->piodev, &sm);
	if (ret < 0) {
		LOG_ERR("%s: no free state machine for RX", dev->name);
		return ret;
	}

	if (!pio_can_add_program(pio, RPI_PICO_PIO_GET_PROGRAM(pio_rx))) {
		LOG_ERR("%s: no room for the PIO RX program", dev->name);
		pio_sm_unclaim(pio, sm);
		return -EBUSY;
	}

	rx->sm = sm;
	rx->offset = pio_add_program(pio, RPI_PICO_PIO_GET_PROGRAM(pio_rx));

	rx->sm_config = pio_get_default_sm_config();
	sm_config_set_in_pins(&rx->sm_config, config->rx_pin);
	sm_config_set_jmp_pin(&rx->sm_config, config->rx_pin);
	/* Autopush at 32 bits: "in x, 32" pushes the whole word. */
	sm_config_set_in_shift(&rx->sm_config, true, true, 32);
	sm_config_set_clkdiv_int_frac(&rx->sm_config, 1, 0);
	/* "mov x, status" is all ones while the RX FIFO holds fewer than 4 words: not full. */
	sm_config_set_mov_status(&rx->sm_config, STATUS_RX_LESSTHAN, PIO_RX_FIFO_DEPTH);
	sm_config_set_wrap(&rx->sm_config, rx->offset + RPI_PICO_PIO_GET_WRAP_TARGET(pio_rx),
			   rx->offset + RPI_PICO_PIO_GET_WRAP(pio_rx));

	/* Stays stopped until receive_sync() starts it; the pin is an input. */
	hw_clear_bits(&pio->ctrl, 1U << sm);
	if (sm_reset(pio, sm, rx->offset, &rx->sm_config) != PICO_OK) {
		LOG_ERR("%s: invalid RX state machine configuration", dev->name);
		pio_remove_program(pio, RPI_PICO_PIO_GET_PROGRAM(pio_rx), rx->offset);
		pio_sm_unclaim(pio, sm);
		return -EINVAL;
	}

	return 0;
}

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

	if (config->has_rx) {
		ret = pio_rx_init(dev);
		if (ret < 0) {
			goto free_tx;
		}
	}

	hw_set_bits(&pio->ctrl, 1U << tx->sm);

	return 0;

free_tx:
	pio_remove_program(pio, RPI_PICO_PIO_GET_PROGRAM(pio_tx), tx->offset);
	pio_sm_unclaim(pio, tx->sm);

	return ret;
}

/* The RX channel exists if the pinctrl state has the "rx_pins" group and dma-names the "rx". */
#define PULSE_IO_PIO_HAS_RX_PINS(inst)                                                             \
	DT_NODE_EXISTS(DT_CHILD(DT_PINCTRL_BY_NAME(DT_DRV_INST(inst), default, 0), rx_pins))

#define PULSE_IO_PIO_HAS_RX(inst)                                                                  \
	UTIL_AND(DT_INST_DMAS_HAS_NAME(inst, rx), PULSE_IO_PIO_HAS_RX_PINS(inst))

#define PULSE_IO_PIO_RX_BUF(inst)                                                                  \
	COND_CODE_1(PULSE_IO_PIO_HAS_RX(inst),                                                     \
		    (static uint32_t pio_rx_buf_##inst[PIO_RX_RING_WORDS]                          \
		     __aligned(PIO_RX_RING_BYTES);),                                              \
		    ())

#define PULSE_IO_PIO_RX_CONFIG(inst)                                                               \
	COND_CODE_1(PULSE_IO_PIO_HAS_RX(inst),                                                     \
		    (.has_rx = true,                                                               \
		     .rx_dma_dev = DEVICE_DT_GET(DT_DMAS_CTLR_BY_NAME(DT_DRV_INST(inst), rx)),     \
		     .rx_buf = pio_rx_buf_##inst,                                                  \
		     .rx_dma_channel = DT_INST_DMAS_CELL_BY_NAME(inst, rx, channel),               \
		     .rx_pin = DT_INST_RPI_PICO_PIO_PIN_BY_NAME(inst, default, 0, rx_pins, 0),),   \
		    (.has_rx = false,))

#define PULSE_IO_PIO_RX_CHECK(inst)                                                                \
	COND_CODE_1(PULSE_IO_PIO_HAS_RX(inst),                                                     \
		    (BUILD_ASSERT(                                                                 \
			     DT_NODE_HAS_STATUS_OKAY(DT_DMAS_CTLR_BY_NAME(DT_DRV_INST(inst), rx)), \
			     "the DMA controller named by dmas must be enabled");),                \
		    ())

#define PULSE_IO_PIO_DEFINE(inst)                                                                  \
	BUILD_ASSERT(DT_INST_DMAS_HAS_NAME(inst, tx), "dma-names must contain \"tx\"");            \
	BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(DT_DMAS_CTLR_BY_NAME(DT_DRV_INST(inst), tx)),         \
		     "the DMA controller named by dmas must be enabled");                          \
	BUILD_ASSERT(DT_INST_DMAS_HAS_NAME(inst, rx) == PULSE_IO_PIO_HAS_RX_PINS(inst),            \
		     "the \"rx_pins\" group and the \"rx\" DMA channel must come together");       \
	PULSE_IO_PIO_RX_CHECK(inst)                                                                \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
	static uint32_t pio_tx_buf_##inst[CONFIG_PULSE_IO_RPI_PICO_PIO_BUF_WORDS];                 \
	PULSE_IO_PIO_RX_BUF(inst)                                                                  \
	static const struct pio_config pio_config_##inst = {                                       \
		.piodev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                     \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
		.tx_dma_dev = DEVICE_DT_GET(DT_DMAS_CTLR_BY_NAME(DT_DRV_INST(inst), tx)),          \
		.tx_buf = pio_tx_buf_##inst,                                                       \
		.tx_buf_words = CONFIG_PULSE_IO_RPI_PICO_PIO_BUF_WORDS,                            \
		.tx_dma_channel = DT_INST_DMAS_CELL_BY_NAME(inst, tx, channel),                    \
		.tx_pin = DT_INST_RPI_PICO_PIO_PIN_BY_NAME(inst, default, 0, pulse_pins, 0),       \
		PULSE_IO_PIO_RX_CONFIG(inst)                                                       \
	};                                                                                         \
	static struct pio_data pio_data_##inst;                                                    \
	DEVICE_DT_INST_DEFINE(inst, pio_init, NULL, &pio_data_##inst, &pio_config_##inst,          \
			      POST_KERNEL, CONFIG_PULSE_IO_INIT_PRIORITY, &pio_api);

DT_INST_FOREACH_STATUS_OKAY(PULSE_IO_PIO_DEFINE)
