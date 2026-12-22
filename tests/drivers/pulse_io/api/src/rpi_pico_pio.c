/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/drivers/pulse_io.h>

#include <hardware/clocks.h>
#include <hardware/gpio.h>

#define BUF_WORDS CONFIG_PULSE_IO_RPI_PICO_PIO_BUF_WORDS
#define MAX_CELLS ((BUF_WORDS - 1) / 2)
/* Output pin of the board overlay (pinmux PIO0_P4); its pad input is enabled there. */
#define TX_PIN    4U
#define PERIOD    13U
#define FRAME_LEN 24U

static const struct device *pio_dev = DEVICE_DT_GET(DT_NODELABEL(pulse_io0));
static struct pulse_io_channel *pio_chan;

static const struct pulse_io_config symbol_cfg = {
	.resolution_hz = 1000000U,
	.mode = PULSE_IO_MODE_SYMBOL,
	.dir = PULSE_IO_DIR_TX,
};

static const struct pulse_io_config cell_cfg = {
	.resolution_hz = 10000000U,
	.cell_period_ticks = PERIOD,
	.mode = PULSE_IO_MODE_CELL,
	.dir = PULSE_IO_DIR_TX,
};

static void pulse_io_rpi_pico_pio_after(void *fixture)
{
	struct pulse_io_channel *held = pio_chan;

	ARG_UNUSED(fixture);

	if (held == NULL) {
		return;
	}

	pio_chan = NULL;
	zassert_ok(pulse_io_channel_release(pio_dev, held));
}

static void get_and_configure(const struct pulse_io_config *cfg)
{
	zassert_ok(pulse_io_channel_get(pio_dev, 0, &pio_chan));
	zassert_ok(pulse_io_channel_configure(pio_dev, pio_chan, cfg));
}

ZTEST(pulse_io_rpi_pico_pio, test_capabilities)
{
	struct pulse_io_caps caps;

	zassert_ok(pulse_io_get_capabilities(pio_dev, &caps));
	zassert_equal(caps.modes, PULSE_IO_MODE_SYMBOL | PULSE_IO_MODE_CELL);
	zassert_true(caps.supports_tx);
	zassert_false(caps.supports_rx);
	zassert_equal(caps.num_channels, 1U);
	zassert_equal(caps.tx_channel_mask, BIT(0));
	zassert_equal(caps.rx_channel_mask, 0U);
	zassert_equal(caps.tx_loop_max, 0U);
	/* The value both modes can hold: SYMBOL takes up to BUF_WORDS - 1, CELL half of that. */
	zassert_equal(caps.tx_max_streaming, (BUF_WORDS - 1U) / 2U);
	zassert_equal(caps.cell_duty_bits, 16U);
	zassert_false(caps.cell_period_per_chunk);
	zassert_equal(caps.min_tick_ns, DIV_ROUND_UP(NSEC_PER_SEC, clock_get_hz(clk_sys)));
}

ZTEST(pulse_io_rpi_pico_pio, test_channel_index)
{
	zassert_equal(pulse_io_channel_get(pio_dev, 1, &pio_chan), -ENODEV);
	zassert_ok(pulse_io_channel_get(pio_dev, 0, &pio_chan));

	struct pulse_io_channel *again;

	zassert_equal(pulse_io_channel_get(pio_dev, 0, &again), -EBUSY);
}

ZTEST(pulse_io_rpi_pico_pio, test_configure_refusals)
{
	struct pulse_io_config cfg = symbol_cfg;

	zassert_ok(pulse_io_channel_get(pio_dev, 0, &pio_chan));

	cfg.dir = PULSE_IO_DIR_RX;
	zassert_equal(pulse_io_channel_configure(pio_dev, pio_chan, &cfg), -ENOTSUP);

	cfg = symbol_cfg;
	cfg.carrier_en = true;
	zassert_equal(pulse_io_channel_configure(pio_dev, pio_chan, &cfg), -ENOTSUP);

	cfg = symbol_cfg;
	cfg.resolution_hz = 0U;
	zassert_equal(pulse_io_channel_configure(pio_dev, pio_chan, &cfg), -EINVAL);

	cfg.resolution_hz = clock_get_hz(clk_sys) + 1U;
	zassert_equal(pulse_io_channel_configure(pio_dev, pio_chan, &cfg), -EINVAL);

	cfg = cell_cfg;
	cfg.cell_period_ticks = 0U;
	zassert_equal(pulse_io_channel_configure(pio_dev, pio_chan, &cfg), -EINVAL);

	cfg = symbol_cfg;
	zassert_ok(pulse_io_channel_configure(pio_dev, pio_chan, &cfg));
	cfg = cell_cfg;
	zassert_ok(pulse_io_channel_configure(pio_dev, pio_chan, &cfg));
}

ZTEST(pulse_io_rpi_pico_pio, test_configure_short_cell_period)
{
	struct pulse_io_config cfg = cell_cfg;

	zassert_ok(pulse_io_channel_get(pio_dev, 0, &pio_chan));

	/* One tick per system clock cycle; the program needs at least 3 cycles. */
	cfg.resolution_hz = clock_get_hz(clk_sys);
	cfg.cell_period_ticks = 2U;
	zassert_equal(pulse_io_channel_configure(pio_dev, pio_chan, &cfg), -EINVAL);

	cfg.cell_period_ticks = 3U;
	zassert_ok(pulse_io_channel_configure(pio_dev, pio_chan, &cfg));
}

/* A refused configure() leaves the configuration of the channel as it was. */
ZTEST(pulse_io_rpi_pico_pio, test_configure_refused_keeps_config)
{
	/* 2 ticks are 2 us at the 1 MHz of symbol_cfg, but too short at clk_sys. */
	struct pulse_symbol symbols[] = {{.duration = 2, .level = 1}};
	struct pulse_io_tx_req req = {.symbols = symbols, .count = ARRAY_SIZE(symbols)};
	struct pulse_io_config cfg = cell_cfg;

	get_and_configure(&symbol_cfg);

	cfg.resolution_hz = clock_get_hz(clk_sys);
	cfg.cell_period_ticks = 2U;
	zassert_equal(pulse_io_channel_configure(pio_dev, pio_chan, &cfg), -EINVAL);

	zassert_ok(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(100)));
}

ZTEST(pulse_io_rpi_pico_pio, test_transmit_symbols)
{
	struct pulse_symbol symbols[] = {
		{.duration = 100, .level = 1},
		{.duration = 200, .level = 0},
		{.duration = 50, .level = 1},
	};
	struct pulse_io_tx_req req = {.symbols = symbols, .count = ARRAY_SIZE(symbols)};

	get_and_configure(&symbol_cfg);
	zassert_ok(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(100)));

	/* Zero duration, and a symbol too long for the 31 bit count. */
	symbols[1].duration = 0;
	zassert_equal(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(100)), -EINVAL);
	symbols[1].duration = 0x7fffffff;
	zassert_equal(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(100)), -EINVAL);

	symbols[1].duration = 200;
	zassert_ok(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(100)));
}

ZTEST(pulse_io_rpi_pico_pio, test_transmit_cells)
{
	struct pulse_cell cells[FRAME_LEN];
	struct pulse_io_tx_req req = {.cells = cells, .count = ARRAY_SIZE(cells)};

	for (size_t i = 0U; i < ARRAY_SIZE(cells); i++) {
		cells[i] = (struct pulse_cell){.duty = ((i % 2U) == 0U) ? 4U : 8U};
	}

	get_and_configure(&cell_cfg);
	zassert_ok(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(100)));

	/* Duty 0 and duty == period each leave out one half of the cell. */
	cells[0].duty = 0U;
	cells[1].duty = PERIOD;
	zassert_ok(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(100)));

	cells[FRAME_LEN - 1U].duty = PERIOD + 1U;
	zassert_equal(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(100)), -EINVAL);

	cells[FRAME_LEN - 1U].duty = 8U;
	zassert_ok(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(100)));
}

ZTEST(pulse_io_rpi_pico_pio, test_transmit_largest_frames)
{
	static struct pulse_symbol symbols[BUF_WORDS - 1];
	static struct pulse_cell cells[MAX_CELLS];
	struct pulse_io_tx_req req = {.symbols = symbols, .count = ARRAY_SIZE(symbols)};

	for (size_t i = 0U; i < ARRAY_SIZE(symbols); i++) {
		symbols[i] = (struct pulse_symbol){.duration = 10, .level = i & 1U};
	}

	/*
	 * SYMBOL mode takes more than tx_max_streaming: BUF_WORDS - 1 symbols plus
	 * the idle terminator fill the buffer.
	 */
	get_and_configure(&symbol_cfg);
	zassert_ok(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(500)));

	/* (BUF_WORDS - 1) / 2 cells, two words each, plus the terminator. */
	for (size_t i = 0U; i < ARRAY_SIZE(cells); i++) {
		cells[i] = (struct pulse_cell){.duty = ((i % 2U) == 0U) ? 4U : 8U};
	}
	req = (struct pulse_io_tx_req){.cells = cells, .count = ARRAY_SIZE(cells)};
	zassert_ok(pulse_io_channel_configure(pio_dev, pio_chan, &cell_cfg));
	zassert_ok(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(500)));
}

ZTEST(pulse_io_rpi_pico_pio, test_transmit_refusals)
{
	static struct pulse_symbol symbols[BUF_WORDS + 1];
	static struct pulse_cell cells[MAX_CELLS + 1];
	struct pulse_io_tx_req req = {.symbols = symbols};

	for (size_t i = 0U; i < ARRAY_SIZE(symbols); i++) {
		symbols[i] = (struct pulse_symbol){.duration = 10, .level = i & 1U};
	}

	/* Not configured yet. */
	zassert_ok(pulse_io_channel_get(pio_dev, 0, &pio_chan));
	req.count = 1U;
	zassert_equal(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(10)), -EINVAL);

	zassert_ok(pulse_io_channel_configure(pio_dev, pio_chan, &symbol_cfg));

	req.count = 0U;
	zassert_equal(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(10)), -EINVAL);

	req.count = BUF_WORDS;
	zassert_equal(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(10)), -ENOMEM);

	req.count = 1U;
	req.loop_count = 1U;
	zassert_equal(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(10)), -ENOTSUP);

	/* Cells need up to two words each. */
	for (size_t i = 0U; i < ARRAY_SIZE(cells); i++) {
		cells[i] = (struct pulse_cell){.duty = 4U};
	}
	zassert_ok(pulse_io_channel_configure(pio_dev, pio_chan, &cell_cfg));
	req = (struct pulse_io_tx_req){.cells = cells, .count = MAX_CELLS + 1U};
	zassert_equal(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(10)), -ENOMEM);
}

static struct k_timer isr_stop_timer;
static volatile int isr_stop_ret;
static volatile int isr_stop_level;

/* Timer expiry runs in ISR context: stop the frame and sample the pin at once. */
static void isr_stop_expired(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	isr_stop_ret = pulse_io_stop(pio_dev, pio_chan);
	isr_stop_level = gpio_get(TX_PIN);
}

/*
 * stop() from an ISR leaves the line idle when it returns, before the
 * transmitting thread has had a chance to run and restore the hardware.
 */
ZTEST(pulse_io_rpi_pico_pio, test_stop_from_isr_idles_line)
{
	struct pulse_symbol symbols[3] = {
		{.duration = 100, .level = 1},
		{.duration = 200, .level = 0},
		{.duration = 50, .level = 1},
	};
	struct pulse_io_tx_req req = {.symbols = symbols, .count = 1U};
	struct pulse_io_config cfg = symbol_cfg;

	k_timer_init(&isr_stop_timer, isr_stop_expired, NULL);
	zassert_ok(pulse_io_channel_get(pio_dev, 0, &pio_chan));

	for (int idle_high = 0; idle_high < 2; idle_high++) {
		cfg.idle_high = (idle_high != 0);
		zassert_ok(pulse_io_channel_configure(pio_dev, pio_chan, &cfg));

		/* One 100 ms symbol at the level opposite to idle, cut after 20 ms. */
		symbols[0] = (struct pulse_symbol){.duration = 100000, .level = !idle_high};
		req.count = 1U;
		isr_stop_ret = -1;
		isr_stop_level = -1;
		k_timer_start(&isr_stop_timer, K_MSEC(20), K_NO_WAIT);

		zassert_equal(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_SECONDS(1)),
			      -ECANCELED);
		k_timer_stop(&isr_stop_timer);
		zassert_equal(isr_stop_ret, 0);
		zassert_equal(isr_stop_level, idle_high, "line not idle right after stop()");

		/* The next frame goes out without a new configure(). */
		symbols[0] = (struct pulse_symbol){.duration = 100, .level = 1};
		req.count = 3U;
		zassert_ok(pulse_io_transmit_sync(pio_dev, pio_chan, &req, K_MSEC(100)));
	}
}

ZTEST(pulse_io_rpi_pico_pio, test_receive)
{
	struct pulse_symbol symbols[1];
	struct pulse_io_rx_req req = {.symbols = symbols, .capacity = ARRAY_SIZE(symbols)};
	size_t count = 0U;

	zassert_ok(pulse_io_channel_get(pio_dev, 0, &pio_chan));
	zassert_equal(pulse_io_receive_sync(pio_dev, pio_chan, &req, &count, K_MSEC(10)), -ENOTSUP);
}

ZTEST_SUITE(pulse_io_rpi_pico_pio, NULL, NULL, NULL, pulse_io_rpi_pico_pio_after, NULL);
