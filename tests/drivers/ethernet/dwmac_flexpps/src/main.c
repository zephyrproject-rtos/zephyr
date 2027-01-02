/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/kernel.h>
#include <zephyr/precision_timing/precision_clock_ptp.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/ztest.h>

static uint32_t mac_read(mm_reg_t addr);
static void mac_write(uint32_t value, mm_reg_t addr);
static int64_t tick_offset;

/* Use the production provider, including the final locked PHC read. Advance guard
 * deadlines on demand, but let real uptime continue to run during stop.
 */
#define sys_read32       mac_read
#define sys_write32      mac_write
#define k_uptime_ticks() (k_uptime_ticks() + tick_offset)
#include "eth_dwmac_flexpps.c"
#undef k_uptime_ticks
#undef sys_write32
#undef sys_read32

#define MAC_BASE       0x40000000U
#define TIMESEL        BIT(28)
#define FIXED_CONTROL  (TIMESEL | BIT(7) | 1U)
#define REARM          IS_ENABLED(CONFIG_ETH_DWMAC_FLEXPPS_REARM)
#define RESOLUTION_NS  (REARM ? 20U : 10U)
#define FIRST_EDGE_NS  (5LL * NSEC_PER_SEC)
#define PULSE_WIDTH_NS (200 * NSEC_PER_MSEC)
#define REG(offset)    registers[((offset) - DWMAC_PTP_MACTSCR) / sizeof(uint32_t)]

static uint32_t registers[(DWMAC_PTP_MACPPSWR - DWMAC_PTP_MACTSCR) / sizeof(uint32_t) + 1];
static struct {
	uint32_t offset;
	uint32_t value;
} writes[24];
static size_t write_count;
static bool target_busy;
static bool hold_command;
static int64_t jump_after_get_ns;
static struct k_spinlock phc_lock;
static struct dwmac_flexpps output;
static struct dwmac_flexpps unavailable;
static struct precision_clock_ptp_adapter adapter;
static const struct precision_clock *clk;

#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
static K_SEM_DEFINE(park_read, 0, 1);
static K_SEM_DEFINE(read_entered, 0, 1);
static K_SEM_DEFINE(read_release, 0, 1);
#endif

static const struct dwmac_flexpps_config config = {
	.base = MAC_BASE,
	/* Exercise the shared parent lock and the HAL's IRQ-only path. */
	.phc_lock = REARM ? &phc_lock : NULL,
	.feature2 = BIT(24),
	.reference_hz = REARM ? 120000000U : 250000000U,
	.resolution_ns = RESOLUTION_NS,
	.min_rate_pct = 90,
	/* Force a falling-edge limit below 50% to exercise default width clamping. */
	.max_rate_pct = 200,
	.has_mcgren = !REARM,
};

static const struct precision_clock_output_config request = {
	.kind = PRECISION_CLOCK_OUTPUT_KIND_WAVEFORM,
	.waveform.first_rising_time = FIRST_EDGE_NS,
	.waveform.period_ns = NSEC_PER_SEC,
	.waveform.width_policy = PRECISION_CLOCK_OUTPUT_WIDTH_EXACT,
	.waveform.pulse_width_ns = PULSE_WIDTH_NS,
};

static uint32_t mac_read(mm_reg_t addr)
{
	uint32_t offset = addr - MAC_BASE;

	__ASSERT_NO_MSG(offset >= DWMAC_PTP_MACTSCR && offset <= DWMAC_PTP_MACPPSWR);
	if (offset == DWMAC_PTP_MACPPSTTNR && target_busy) {
		return REG(offset) | BIT(31);
	}
	if (offset == DWMAC_PTP_MACPPSCR && !hold_command && (REG(offset) & BIT(4))) {
		REG(offset) &= ~GENMASK(3, 0);
	}
	return REG(offset);
}

static void mac_write(uint32_t value, mm_reg_t addr)
{
	uint32_t offset = addr - MAC_BASE;

	__ASSERT_NO_MSG(offset >= DWMAC_PTP_MACTSCR && offset <= DWMAC_PTP_MACPPSWR);
	__ASSERT_NO_MSG(write_count < ARRAY_SIZE(writes));
	writes[write_count].offset = offset;
	writes[write_count++].value = value;
	REG(offset) = value;
}

static void set_phc(int64_t ns)
{
	REG(DWMAC_PTP_MACSTSR) = ns / NSEC_PER_SEC;
	REG(DWMAC_PTP_MACSTNR) = ns % NSEC_PER_SEC;
}

static int clock_get(const struct device *dev, struct net_ptp_time *tm)
{
	ARG_UNUSED(dev);
	K_SPINLOCK(&phc_lock) {
		dwmac_ptp_read_digital_locked(MAC_BASE, tm);
	}
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	/* Park only the requested preliminary read, outside the PHC spinlock. */
	if (k_sem_take(&park_read, K_NO_WAIT) == 0) {
		k_sem_give(&read_entered);
		if (k_sem_take(&read_release, K_SECONDS(2)) != 0) {
			return -ETIMEDOUT;
		}
	}
#endif
	/* Simulate a PHC step between the adapter/worker read and the final check. */
	if (jump_after_get_ns != 0) {
		set_phc(jump_after_get_ns);
		jump_after_get_ns = 0;
	}
	return 0;
}

static DEVICE_API(ptp_clock, clock_api) = {
	.get = clock_get,
	.output = &dwmac_flexpps_provider,
};

DEVICE_DEFINE(test_clock, "test_clock", NULL, NULL, &output, NULL, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &clock_api);
DEVICE_DEFINE(unavailable_clock, "unavailable_clock", NULL, NULL, &unavailable, NULL, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &clock_api);

static void check_write(size_t index, uint32_t offset, uint32_t value)
{
	zassert_true(index < write_count);
	zassert_equal(writes[index].offset, offset, "write %zu: wrong register", index);
	zassert_equal(writes[index].value, value, "write %zu: got %#x, expected %#x", index,
		      writes[index].value, value);
}

static void check_command(size_t index, uint32_t command)
{
	/* Enable flexible mode, select output only, leave TIMESEL and reserved bits alone. */
	uint32_t control = TIMESEL | (REARM ? BIT(7) : 0U) | (3U << 5) | BIT(4) | command;

	check_write(index, DWMAC_PTP_MACPPSCR, control);
}

static void check_status(int error, bool configured)
{
	struct precision_clock_output_status status;

	zassert_equal(precision_clock_output_get_status(clk, 0, &status), error);
	zassert_equal(status.configured, configured);
	zassert_false(status.hardware_active_valid);
	if (configured) {
		zassert_equal(status.config.kind, PRECISION_CLOCK_OUTPUT_KIND_WAVEFORM);
		zassert_equal(status.config.waveform.first_rising_time, FIRST_EDGE_NS);
		zassert_equal(status.config.waveform.period_ns, NSEC_PER_SEC);
		zassert_equal(status.config.waveform.width_policy,
			      PRECISION_CLOCK_OUTPUT_WIDTH_EXACT);
		zassert_equal(status.config.waveform.pulse_width_ns, PULSE_WIDTH_NS);
	}
}

static void *setup(void)
{
	const struct device *dev = DEVICE_GET(test_clock);
	struct precision_clock_output_caps caps;

	precision_clock_ptp_init(&adapter, dev);
	clk = precision_clock_ptp_get(&adapter);
	REG(DWMAC_PTP_MACPPSCR) = FIXED_CONTROL;
	zassert_true(dwmac_flexpps_prepare(dev, &config));
	zassert_equal(write_count, 0U);
	zassert_equal(precision_clock_output_get_caps(clk, &caps), -ENOTSUP);
	dwmac_flexpps_init(dev);
	zassert_equal(write_count, 2U);
	check_command(0, 3);
	check_command(1, 5);
	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);
	write_count = 0;
	tick_offset = 0;
	jump_after_get_ns = 0;
	REG(DWMAC_PTP_MACPPSCR) = FIXED_CONTROL;
	set_phc(4LL * NSEC_PER_SEC);
}

ZTEST(dwmac_flexpps, test_increment_and_addend)
{
	uint32_t h563_ns = dwmac_flexpps_increment(17);
	uint32_t h5f5_ns = dwmac_flexpps_increment(9);

	zassert_equal(h563_ns, 20);
	zassert_equal(h5f5_ns, 10);
	zassert_equal(dwmac_flexpps_increment(21), 25);
	zassert_equal(dwmac_flexpps_increment(251), 0);

	/* 50 MHz from 120 MHz, 100 MHz from 250 MHz, and the unmodified fixed PPS clocks. */
	zassert_equal(dwmac_ptp_nominal_addend(NSEC_PER_SEC, h563_ns, 120000000U), 0x6aaaaaaaU);
	zassert_equal(dwmac_ptp_nominal_addend(NSEC_PER_SEC, h5f5_ns, 250000000U), 0x66666666U);
	zassert_equal(dwmac_ptp_nominal_addend(NSEC_PER_SEC, 17, 120000000U), 0x7d7d7d6eU);
	zassert_equal(dwmac_ptp_nominal_addend(NSEC_PER_SEC, 9, 240000000U), 0x7684bd9fU);
}

ZTEST(dwmac_flexpps, test_unavailable)
{
	const struct device *dev = DEVICE_GET(unavailable_clock);
	struct precision_clock_ptp_adapter other;
	struct precision_clock_output_caps caps;
	struct dwmac_flexpps_config cfg = config;
	const struct precision_clock *other_clk;

	precision_clock_ptp_init(&other, dev);
	other_clk = precision_clock_ptp_get(&other);
	cfg.feature2 = BIT(28); /* Auxiliary snapshots, no PPS outputs. */
	zassert_false(dwmac_flexpps_prepare(dev, &cfg));
	cfg.feature2 = BIT(24);
	cfg.resolution_ns = 0;
	zassert_false(dwmac_flexpps_prepare(dev, &cfg));
	cfg.resolution_ns = 500;
	zassert_false(dwmac_flexpps_prepare(dev, &cfg));
	cfg.resolution_ns = 17;
	zassert_false(dwmac_flexpps_prepare(dev, &cfg));
	cfg.resolution_ns = config.resolution_ns;
	cfg.reference_hz = NSEC_PER_SEC / cfg.resolution_ns - 1;
	zassert_false(dwmac_flexpps_prepare(dev, &cfg));
	zassert_equal(precision_clock_output_get_caps(other_clk, &caps), -ENOTSUP);
	zassert_equal(REG(DWMAC_PTP_MACPPSCR), FIXED_CONTROL);
	zassert_equal(write_count, 0U);

	zassert_true(dwmac_flexpps_prepare(dev, &config));
	target_busy = true;
	dwmac_flexpps_init(dev);
	zassert_equal(precision_clock_output_get_caps(other_clk, &caps), -ENOTSUP);
	zassert_equal(REG(DWMAC_PTP_MACPPSCR), FIXED_CONTROL);
	zassert_equal(write_count, 0U);
}

ZTEST(dwmac_flexpps, test_waveform)
{
	struct precision_clock_output_caps caps;
	struct precision_clock_output_status status;

	zassert_ok(precision_clock_output_get_caps(clk, &caps));
	zassert_equal(caps.channel_count, 1U);
	zassert_equal(caps.channels[0].resolution_ns, RESOLUTION_NS);
	zassert_equal(caps.channels[0].min_lead_time_ns, NSEC_PER_MSEC);
	zassert_equal(caps.channels[0].flags,
		      PRECISION_CLOCK_OUTPUT_CAP_WAVEFORM |
			      PRECISION_CLOCK_OUTPUT_CAP_PROGRAMMABLE_WIDTH);
	zassert_equal(precision_clock_output_start(clk, 1, &request), -ENOTSUP);
	zassert_equal(precision_clock_output_get_status(clk, 1, &status), -ENOTSUP);
	zassert_equal(precision_clock_output_stop(clk, 1), -ENOTSUP);
	zassert_ok(precision_clock_output_start(clk, 0, &request));
	check_status(0, true);
	zassert_equal(precision_clock_output_start(clk, 0, &request), -EBUSY);
	zassert_equal(write_count, 5U);
	check_write(0, DWMAC_PTP_MACPPSTTNR, 0);
	check_write(1, DWMAC_PTP_MACPPSTTSR, 5);
	check_write(2, DWMAC_PTP_MACPPSIR, REARM ? 49999999U : 99999999U);
	check_write(3, DWMAC_PTP_MACPPSWR, REARM ? 9999999U : 19999999U);
	check_command(4, REARM ? 1 : 2);
	zassert_ok(precision_clock_output_stop(clk, 0));
	zassert_ok(precision_clock_output_stop(clk, 0));
	check_status(0, false);
	zassert_equal(write_count, 7U);
	check_command(5, 3);
	check_command(6, 5);
}

ZTEST(dwmac_flexpps, test_default_width)
{
	struct precision_clock_output_config req = request;
	struct precision_clock_output_caps caps;
	struct precision_clock_output_status status;
	precision_time_t width;

	zassert_ok(precision_clock_output_get_caps(clk, &caps));
	req.waveform.width_policy = PRECISION_CLOCK_OUTPUT_WIDTH_PROVIDER_DEFAULT;
	if (REARM) {
		width = caps.channels[0].max_pulse_width_ns;
		zassert_true(width < NSEC_PER_SEC / 2);
	} else {
		req.waveform.period_ns = 5 * RESOLUTION_NS;
		width = 2 * RESOLUTION_NS;
	}
	zassert_ok(precision_clock_output_start(clk, 0, &req));
	check_write(3, DWMAC_PTP_MACPPSWR, width / RESOLUTION_NS - 1);
	zassert_ok(precision_clock_output_get_status(clk, 0, &status));
	zassert_equal(status.config.waveform.width_policy,
		      PRECISION_CLOCK_OUTPUT_WIDTH_PROVIDER_DEFAULT);
	zassert_ok(precision_clock_output_stop(clk, 0));
}

ZTEST(dwmac_flexpps, test_precommand_rejections)
{
	struct precision_clock_output_config req = request;

	req.waveform.first_rising_time++;
	zassert_equal(precision_clock_output_start(clk, 0, &req), -ERANGE);
	req.waveform.first_rising_time = BIT64(32) * NSEC_PER_SEC;
	zassert_equal(precision_clock_output_start(clk, 0, &req), -ERANGE);
	req = request;
	req.waveform.pulse_width_ns++;
	zassert_equal(precision_clock_output_start(clk, 0, &req), -ERANGE);
	req = request;
	req.waveform.period_ns++;
	zassert_equal(precision_clock_output_start(clk, 0, &req), -ERANGE);

	target_busy = true;
	zassert_equal(precision_clock_output_start(clk, 0, &request), -EBUSY);
	check_status(0, false);
	target_busy = false;
	jump_after_get_ns = FIRST_EDGE_NS - NSEC_PER_MSEC / 2;
	zassert_equal(precision_clock_output_start(clk, 0, &request), -ETIME);
	check_status(0, false);
	zassert_equal(write_count, 0U);
}

ZTEST(dwmac_flexpps, test_uncertain_command)
{
	hold_command = true;
	zassert_equal(precision_clock_output_start(clk, 0, &request), -EINPROGRESS);
	check_status(-EBUSY, true);
	zassert_equal(precision_clock_output_stop(clk, 0), -EBUSY);
	check_status(-EBUSY, true);
	zassert_equal(precision_clock_output_start(clk, 0, &request), -EBUSY);
	zassert_equal(write_count, 5U);
	hold_command = false;
	zassert_ok(precision_clock_output_stop(clk, 0));
	check_command(5, 3);
	check_command(6, 5);
	check_status(0, false);
	zassert_ok(precision_clock_output_start(clk, 0, &request));
	zassert_ok(precision_clock_output_stop(clk, 0));
}

#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
static struct k_work_sync flush_sync;

static void flush_at(int64_t ns)
{
	set_phc(ns);
	zassert_true(k_work_flush_delayable(&output.output_rearm_work, &flush_sync));
}

ZTEST(dwmac_flexpps, test_rearm_guards_and_phase)
{
	int64_t stop_ticks;

	zassert_ok(precision_clock_output_start(clk, 0, &request));
	flush_at(FIRST_EDGE_NS);
	flush_at(FIRST_EDGE_NS + 300 * NSEC_PER_MSEC);
	zassert_equal(write_count, 5U);
	tick_offset += k_ms_to_ticks_ceil64(250);
	flush_at(FIRST_EDGE_NS + 300 * NSEC_PER_MSEC);
	zassert_equal(write_count, 9U);
	check_write(5, DWMAC_PTP_MACPPSTTNR, 0);
	check_write(6, DWMAC_PTP_MACPPSTTSR, 6);
	check_write(7, DWMAC_PTP_MACPPSWR, 9999999U);
	check_command(8, 1);
	check_status(0, true);

	stop_ticks = k_uptime_ticks();
	zassert_ok(precision_clock_output_stop(clk, 0));
	zassert_true(k_uptime_ticks() - stop_ticks >= k_ms_to_ticks_ceil64(223));
	check_command(9, 3);
	check_command(10, 5);
	zassert_false(k_work_delayable_is_pending(&output.output_rearm_work));
	set_phc(FIRST_EDGE_NS + 2 * NSEC_PER_SEC);
	zassert_false(k_work_flush_delayable(&output.output_rearm_work, &flush_sync));
	zassert_equal(write_count, 11U);
}

static K_THREAD_STACK_DEFINE(stop_stack, 1024);
static struct k_thread stop_thread;
static k_tid_t stop_tid;
static K_SEM_DEFINE(stop_started, 0, 1);
static int stop_result;
static size_t writes_at_stop;

static void stop_output(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&stop_started);
	stop_result = precision_clock_output_stop(clk, 0);
	writes_at_stop = write_count;
}

static int join_stop_thread(void)
{
	int ret = k_thread_join(stop_tid, K_SECONDS(1));

	if (ret == 0) {
		stop_tid = NULL;
	}
	return ret;
}

ZTEST(dwmac_flexpps, test_stop_during_rearm)
{
	int early_join;

	zassert_ok(precision_clock_output_start(clk, 0, &request));
	flush_at(FIRST_EDGE_NS);
	tick_offset += k_ms_to_ticks_ceil64(250);
	set_phc(FIRST_EDGE_NS + 300 * NSEC_PER_MSEC);
	k_sem_give(&park_read);
	zassert_ok(k_sem_take(&read_entered, K_SECONDS(1)));

	/* On native_sim the cooperative stopper runs until it blocks on the active worker. */
	stop_tid = k_thread_create(&stop_thread, stop_stack, K_THREAD_STACK_SIZEOF(stop_stack),
				   stop_output, NULL, NULL, NULL, K_PRIO_COOP(0), 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&stop_started, K_SECONDS(1)));
	early_join = k_thread_join(stop_tid, K_NO_WAIT);
	k_sem_give(&read_release);
	zassert_ok(join_stop_thread());
	zassert_equal(early_join, -EBUSY, "stop returned during the worker's PHC read");
	zassert_ok(stop_result);

	/* The in-flight pulse can finish arming, but its rescheduled work must be gone. */
	check_command(8, 1);
	check_command(9, 3);
	check_command(10, 5);
	zassert_equal(writes_at_stop, 11U);
	check_status(0, false);
	set_phc(FIRST_EDGE_NS + 2 * NSEC_PER_SEC);
	zassert_false(k_work_flush_delayable(&output.output_rearm_work, &flush_sync));
	zassert_equal(write_count, writes_at_stop);
}

ZTEST(dwmac_flexpps, test_recheck_falling_edge)
{
	zassert_ok(precision_clock_output_start(clk, 0, &request));
	flush_at(FIRST_EDGE_NS);
	tick_offset += k_ms_to_ticks_ceil64(250);
	jump_after_get_ns = FIRST_EDGE_NS + 100 * NSEC_PER_MSEC;
	flush_at(FIRST_EDGE_NS + 300 * NSEC_PER_MSEC);
	check_status(0, true);
	zassert_equal(write_count, 5U);
	flush_at(FIRST_EDGE_NS + 300 * NSEC_PER_MSEC);
	check_write(6, DWMAC_PTP_MACPPSTTSR, 6);
	check_command(8, 1);
	zassert_ok(precision_clock_output_stop(clk, 0));
}

ZTEST(dwmac_flexpps, test_missed_rearm_keeps_ownership)
{
	struct precision_clock_output_config next = request;

	zassert_ok(precision_clock_output_start(clk, 0, &request));
	flush_at(FIRST_EDGE_NS);
	tick_offset += k_ms_to_ticks_ceil64(250);
	flush_at(FIRST_EDGE_NS + NSEC_PER_SEC);
	check_status(-ETIME, true);
	zassert_equal(write_count, 7U);
	check_command(5, 3);
	check_command(6, 5);
	zassert_false(k_work_delayable_is_pending(&output.output_rearm_work));
	next.waveform.first_rising_time += 2LL * NSEC_PER_SEC;
	zassert_equal(precision_clock_output_start(clk, 0, &next), -EBUSY);
	zassert_ok(precision_clock_output_stop(clk, 0));
	check_status(0, false);
	zassert_ok(precision_clock_output_start(clk, 0, &next));
	zassert_ok(precision_clock_output_stop(clk, 0));
}
#endif

static void after(void *fixture)
{
	ARG_UNUSED(fixture);
	target_busy = false;
	hold_command = false;
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	/* A failed assertion may leave the read armed or the worker already parked. */
	k_sem_reset(&park_read);
	k_sem_give(&read_release);
	if (stop_tid != NULL) {
		zexpect_ok(join_stop_thread());
	}
#endif
	/* Drain the worker before resetting barriers or reusing the register model. */
	zexpect_ok(precision_clock_output_stop(clk, 0));
#ifdef CONFIG_ETH_DWMAC_FLEXPPS_REARM
	k_sem_reset(&read_entered);
	k_sem_reset(&read_release);
	k_sem_reset(&stop_started);
#endif
}

ZTEST_SUITE(dwmac_flexpps, NULL, setup, before, after, NULL);
