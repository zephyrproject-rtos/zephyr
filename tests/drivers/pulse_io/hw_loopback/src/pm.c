/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/pm/state.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/pulse_io.h>

#if defined(CONFIG_SMP)
#include <zephyr/arch/cpu.h>
#endif

#define RESOLUTION_HZ 1000000U

/* bit timings in ticks of the 1 MHz resolution */
#define BIT0_HIGH        25U
#define BIT0_LOW         75U
#define BIT1_HIGH        75U
#define BIT1_LOW         25U
#define DECODE_TOLERANCE 12U

#define PAYLOAD_LEN  5U
#define PAYLOAD_SYMS (PAYLOAD_LEN * 8U * 2U)

#define PM_MIN_IDLE_MS    100U
#define PM_IDLE_MARGIN_MS 10U

/* console output holds the system awake; let it drain before idling */
#define SETTLE_MS 50U

/* a frame long enough to still be transmitting when it is stopped */
#define LONG_SYMS  60U
#define LONG_TICKS 20000U
#define STOP_MS    300U

static const struct device *dev = DEVICE_DT_GET(DT_ALIAS(pulse_io0));

static const struct pulse_io_bit_template tmpl = {
	.zero = {{.duration = BIT0_HIGH, .level = 1}, {.duration = BIT0_LOW, .level = 0}},
	.one = {{.duration = BIT1_HIGH, .level = 1}, {.duration = BIT1_LOW, .level = 0}},
	.msb_first = true,
};

static const struct pulse_io_config tx_cfg = {
	.mode = PULSE_IO_MODE_SYMBOL,
	.dir = PULSE_IO_DIR_TX,
	.resolution_hz = RESOLUTION_HZ,
};

static const struct pulse_io_config rx_cfg = {
	.mode = PULSE_IO_MODE_SYMBOL,
	.dir = PULSE_IO_DIR_RX,
	.resolution_hz = RESOLUTION_HZ,
	.rx_idle_threshold_ticks = 300U,
	.rx_filter_ticks = 1U,
};

static struct pulse_io_channel *tx_chan;
static struct pulse_io_channel *rx_chan;
static uint8_t tx_index;
static uint8_t rx_index;

static struct pulse_symbol tx_syms[PAYLOAD_SYMS + LONG_SYMS];
static struct pulse_symbol rx_syms[PAYLOAD_SYMS + 16U];

static K_THREAD_STACK_DEFINE(tx_stack, 2048);
static struct k_thread tx_thread;
static struct pulse_io_tx_req tx_req;
static volatile int tx_result;

static atomic_t pm_entries[PM_STATE_COUNT];
static bool pm_notifier_on;

static int pick_and_configure(uint32_t mask, const struct pulse_io_config *cfg,
			      struct pulse_io_channel **chan, uint8_t *index)
{
	for (uint8_t i = 0U; i < 32U; i++) {
		if ((mask & BIT(i)) == 0U) {
			continue;
		}
		if (pulse_io_channel_get(dev, i, chan) != 0) {
			continue;
		}
		if (pulse_io_channel_configure(dev, *chan, cfg) == 0) {
			*index = i;
			return 0;
		}
		pulse_io_channel_release(dev, *chan);
	}

	return -ENODEV;
}

static int open_tx(void)
{
	struct pulse_io_caps caps;
	int ret;

	ret = pulse_io_get_capabilities(dev, &caps);
	if (ret != 0) {
		TC_PRINT("pulse_io_get_capabilities failed (%d)\n", ret);
		return -TC_FAIL;
	}

	ret = pick_and_configure(caps.tx_channel_mask, &tx_cfg, &tx_chan, &tx_index);
	if (ret != 0) {
		TC_PRINT("no transmit channel with a routed pin (%d)\n", ret);
		return -TC_FAIL;
	}

	return TC_PASS;
}

static int open_rx(void)
{
	struct pulse_io_caps caps;
	uint32_t mask;
	int ret;

	ret = pulse_io_get_capabilities(dev, &caps);
	if (ret != 0) {
		TC_PRINT("pulse_io_get_capabilities failed (%d)\n", ret);
		return -TC_FAIL;
	}

	mask = caps.rx_channel_mask;
	if (tx_chan != NULL) {
		mask &= ~BIT(tx_index);
	}

	ret = pick_and_configure(mask, &rx_cfg, &rx_chan, &rx_index);
	if (ret != 0) {
		TC_PRINT("no receive channel with a routed pin (%d)\n", ret);
		return -TC_FAIL;
	}

	return TC_PASS;
}

static void close_channels(void)
{
	if (tx_chan != NULL) {
		pulse_io_channel_release(dev, tx_chan);
		tx_chan = NULL;
	}
	if (rx_chan != NULL) {
		pulse_io_channel_release(dev, rx_chan);
		rx_chan = NULL;
	}
}

static void count_state_entry(enum pm_state state)
{
	if (state < PM_STATE_COUNT) {
		atomic_inc(&pm_entries[state]);
	}
}

static struct pm_notifier pm_state_notifier = {
	.state_entry = count_state_entry,
};

static void reset_state_counts(void)
{
	for (size_t state = 0U; state < (size_t)PM_STATE_COUNT; state++) {
		atomic_clear(&pm_entries[state]);
	}
}

static bool report_state_counts(void)
{
	bool entered = false;

	for (size_t state = 0U; state < (size_t)PM_STATE_COUNT; state++) {
		atomic_val_t count = atomic_get(&pm_entries[state]);

		if (count > 0) {
			printk("entered %s, count %ld\n",
			       pm_state_to_str((enum pm_state)state), (long)count);
			entered = true;
		}
	}

	return entered;
}

static uint8_t get_cpu_id(void)
{
#if defined(CONFIG_SMP)
	return arch_curr_cpu()->id;
#else
	return 0U;
#endif
}

static uint32_t get_sleep_time_ms(const struct pm_state_info *state)
{
	uint64_t need_us = (uint64_t)state->min_residency_us + state->exit_latency_us;
	uint64_t need_ms = DIV_ROUND_UP(need_us, 1000ULL);

	if (need_ms < PM_MIN_IDLE_MS) {
		return PM_MIN_IDLE_MS;
	}

	return (uint32_t)need_ms + PM_IDLE_MARGIN_MS;
}

static void lock_other_states(const struct pm_state_info *states, uint8_t count,
			      const struct pm_state_info *keep, bool lock)
{
	for (uint8_t i = 0U; i < count; i++) {
		if (&states[i] == keep) {
			continue;
		}

		if (lock) {
			pm_policy_state_lock_get(states[i].state, states[i].substate_id);
		} else {
			pm_policy_state_lock_put(states[i].state, states[i].substate_id);
		}
	}
}

static int check_state_entry(const struct pm_state_info *state, uint32_t idle_ms)
{
	k_msleep(SETTLE_MS);
	reset_state_counts();
	k_msleep(idle_ms);
	(void)report_state_counts();

	if (atomic_get(&pm_entries[state->state]) <= 0) {
		TC_PRINT("power state %s was not entered\n", pm_state_to_str(state->state));
		return -TC_FAIL;
	}

	return TC_PASS;
}

static void tx_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	k_sleep(K_MSEC(100));
	tx_result = pulse_io_transmit_sync(dev, tx_chan, &tx_req, K_SECONDS(2));
}

static void transmit_in_background(const struct pulse_symbol *syms, size_t count)
{
	tx_req = (struct pulse_io_tx_req){.symbols = syms, .count = count};
	tx_result = -EINPROGRESS;
	k_thread_create(&tx_thread, tx_stack, K_THREAD_STACK_SIZEOF(tx_stack), tx_thread_fn, NULL,
			NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
}

/*
 * Send one byte pattern over the loopback pad and check that it decodes
 * back unchanged. The receiver is armed before the transmit thread starts,
 * so the channel is also active across an idle gap the system would
 * otherwise sleep through.
 */
static int verify_roundtrip(void)
{
	static const uint8_t payload[PAYLOAD_LEN] = {0xa5, 0x00, 0xff, 0x42, 0x17};
	uint8_t decoded[PAYLOAD_LEN];
	size_t produced = 0U;
	size_t received = 0U;
	int ret;

	ret = pulse_io_encode_bytes(&tmpl, payload, PAYLOAD_LEN, tx_syms,
				    ARRAY_SIZE(tx_syms), &produced);
	if ((ret != 0) || (produced != PAYLOAD_SYMS)) {
		TC_PRINT("encode failed (ret %d, produced %zu)\n", ret, produced);
		return -TC_FAIL;
	}

	/*
	 * A trailing marker pulse makes the receiver measure the last
	 * data symbol in full before the line goes idle.
	 */
	tx_syms[produced++] = (struct pulse_symbol){.duration = BIT0_HIGH, .level = 1};

	transmit_in_background(tx_syms, produced);

	ret = pulse_io_receive_sync(dev, rx_chan,
				    &(struct pulse_io_rx_req){
					    .symbols = rx_syms,
					    .capacity = ARRAY_SIZE(rx_syms),
				    },
				    &received, K_SECONDS(2));
	(void)k_thread_join(&tx_thread, K_FOREVER);

	if (ret != 0) {
		TC_PRINT("receive failed (%d)\n", ret);
		return -TC_FAIL;
	}
	if (tx_result != 0) {
		TC_PRINT("transmit failed (%d)\n", tx_result);
		return -TC_FAIL;
	}
	if (received < PAYLOAD_SYMS) {
		TC_PRINT("received %zu of %u symbols\n", received, PAYLOAD_SYMS);
		return -TC_FAIL;
	}

	ret = pulse_io_decode_bytes(&tmpl, DECODE_TOLERANCE, rx_syms, PAYLOAD_SYMS, decoded,
				    sizeof(decoded), &produced);
	if ((ret != 0) || (produced != PAYLOAD_LEN)) {
		TC_PRINT("decode failed (ret %d, produced %zu)\n", ret, produced);
		return -TC_FAIL;
	}
	if (memcmp(decoded, payload, PAYLOAD_LEN) != 0) {
		TC_PRINT("decoded payload does not match\n");
		return -TC_FAIL;
	}

	return TC_PASS;
}

static void run_in_each_state(int (*fn)(const struct pm_state_info *state, uint32_t idle_ms))
{
	const struct pm_state_info *states;
	uint8_t count = pm_state_cpu_get_all(get_cpu_id(), &states);
	bool tested = false;

	for (uint8_t i = 0U; i < count; i++) {
		const struct pm_state_info *state = &states[i];
		uint32_t sleep_ms;
		int ret;

		if (state->state == PM_STATE_SOFT_OFF) {
			continue;
		}

		sleep_ms = get_sleep_time_ms(state);
		tested = true;
		if (state->substate_id == 0U) {
			printk("testing %s for %u ms\n", pm_state_to_str(state->state), sleep_ms);
		} else {
			printk("testing %s substate %u for %u ms\n", pm_state_to_str(state->state),
			       state->substate_id, sleep_ms);
		}

		lock_other_states(states, count, state, true);
		ret = fn(state, sleep_ms);
		close_channels();
		lock_other_states(states, count, state, false);
		zassert_equal(ret, TC_PASS);
	}

	zassert_true(tested, "no idle power state is enabled");
}

static int check_between_transfers(const struct pm_state_info *state, uint32_t idle_ms)
{
	int ret;

	ret = open_tx();
	if (ret != TC_PASS) {
		return ret;
	}

	/*
	 * Sleep between the first and second configure so a shared group clock
	 * that is not restored across sleep is caught before any transfer runs.
	 */
	ret = check_state_entry(state, idle_ms);
	if (ret != TC_PASS) {
		return ret;
	}

	ret = open_rx();
	if (ret != TC_PASS) {
		return ret;
	}

	ret = verify_roundtrip();
	if (ret != TC_PASS) {
		return ret;
	}

	ret = check_state_entry(state, idle_ms);
	if (ret != TC_PASS) {
		return ret;
	}

	return verify_roundtrip();
}

static int check_after_stop(const struct pm_state_info *state, uint32_t idle_ms)
{
	int ret;

	ret = open_tx();
	if (ret != TC_PASS) {
		return ret;
	}

	ret = open_rx();
	if (ret != TC_PASS) {
		return ret;
	}

	for (size_t i = 0U; i < LONG_SYMS; i++) {
		tx_syms[i] = (struct pulse_symbol){
			.duration = LONG_TICKS,
			.level = ((i & 1U) == 0U) ? 1U : 0U,
		};
	}
	transmit_in_background(tx_syms, LONG_SYMS);

	k_sleep(K_MSEC(STOP_MS));
	ret = pulse_io_stop(dev, tx_chan);
	(void)k_thread_join(&tx_thread, K_FOREVER);

	if (ret != 0) {
		TC_PRINT("pulse_io_stop failed (%d)\n", ret);
		return -TC_FAIL;
	}
	if (tx_result != -ECANCELED) {
		TC_PRINT("expected -ECANCELED, got %d\n", tx_result);
		return -TC_FAIL;
	}

	ret = check_state_entry(state, idle_ms);
	if (ret != TC_PASS) {
		return ret;
	}

	return verify_roundtrip();
}

static int check_after_receive_timeout(const struct pm_state_info *state, uint32_t idle_ms)
{
	size_t received = 0U;
	int ret;

	ret = open_tx();
	if (ret != TC_PASS) {
		return ret;
	}

	ret = open_rx();
	if (ret != TC_PASS) {
		return ret;
	}

	ret = pulse_io_receive_sync(dev, rx_chan,
				    &(struct pulse_io_rx_req){
					    .symbols = rx_syms,
					    .capacity = ARRAY_SIZE(rx_syms),
				    },
				    &received, K_MSEC(200));
	if (ret != -ETIMEDOUT) {
		TC_PRINT("expected -ETIMEDOUT, got %d\n", ret);
		return -TC_FAIL;
	}

	ret = check_state_entry(state, idle_ms);
	if (ret != TC_PASS) {
		return ret;
	}

	return verify_roundtrip();
}

ZTEST(pulse_io_pm, test_sleep_between_transfers)
{
	run_in_each_state(check_between_transfers);
}

/* The transmitter was halted with a frame still in flight. */
ZTEST(pulse_io_pm, test_sleep_after_stop)
{
	run_in_each_state(check_after_stop);
}

/* The receiver was halted by its own timeout, the path a transfer takes
 * when it never completes.
 */
ZTEST(pulse_io_pm, test_sleep_after_receive_timeout)
{
	run_in_each_state(check_after_receive_timeout);
}

static void *pm_setup(void)
{
	zassert_true(device_is_ready(dev));
	pm_notifier_register(&pm_state_notifier);
	pm_notifier_on = true;

	return NULL;
}

static void pm_teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	if (pm_notifier_on) {
		(void)pm_notifier_unregister(&pm_state_notifier);
		pm_notifier_on = false;
	}
}

static void pm_before(void *fixture)
{
	ARG_UNUSED(fixture);

	tx_chan = NULL;
	rx_chan = NULL;
}

static void pm_after(void *fixture)
{
	ARG_UNUSED(fixture);

	close_channels();
}

ZTEST_SUITE(pulse_io_pm, NULL, pm_setup, pm_before, pm_after, pm_teardown);
