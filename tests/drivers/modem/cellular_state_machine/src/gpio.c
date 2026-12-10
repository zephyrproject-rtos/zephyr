/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_helpers.h"

#include <zephyr/device.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/modem/modem_cellular.h>
#include <modem_cellular_test.h>
#include <zephyr/ztest.h>

#define AUTOSTART_STARTUP_TIME_MS DT_PROP(DT_NODELABEL(modem_autostart), startup_time_ms)
#define SLOW_RESET_POWER_ON_DELAY_MS DT_PROP(DT_NODELABEL(modem_slow), reset_power_on_delay_ms)
#define STATUS_SHUTDOWN_TIME_MS      DT_PROP(DT_NODELABEL(modem_status), shutdown_time_ms)
#define NO_SHUTDOWN_POWER_PULSE_MS DT_PROP(DT_NODELABEL(modem_no_shutdown), power_pulse_duration_ms)
#define SHUTDOWN_PULSE_POWER_PULSE_MS                                                              \
	DT_PROP(DT_NODELABEL(modem_shutdown_pulse), power_pulse_duration_ms)
#define SHUTDOWN_PULSE_SHUTDOWN_PULSE_MS                                                           \
	DT_PROP(DT_NODELABEL(modem_shutdown_pulse), shutdown_power_pulse_duration_ms)

/* Timeouts are rounded up to whole ticks and expire on the tick after that */
#define PULSE_TOLERANCE_MS (2 * MSEC_PER_SEC / CONFIG_SYS_CLOCK_TICKS_PER_SEC)

BUILD_ASSERT(SHUTDOWN_PULSE_SHUTDOWN_PULSE_MS > SHUTDOWN_PULSE_POWER_PULSE_MS + PULSE_TOLERANCE_MS,
	     "pulse durations must be distinguishable");

static const struct device *const modem = DEVICE_DT_GET(DT_ALIAS(modem));
static const struct device *const modem_hold = DEVICE_DT_GET(DT_NODELABEL(modem_hold));
static const struct device *const modem_resume = DEVICE_DT_GET(DT_NODELABEL(modem_resume));
static const struct device *const modem_recovery = DEVICE_DT_GET(DT_NODELABEL(modem_recovery));
static const struct device *const modem_autostart =
	DEVICE_DT_GET(DT_NODELABEL(modem_autostart));
static const struct device *const modem_status = DEVICE_DT_GET(DT_NODELABEL(modem_status));
static const struct device *const modem_autostart_status =
	DEVICE_DT_GET(DT_NODELABEL(modem_autostart_status));
static const struct device *const modem_no_shutdown =
	DEVICE_DT_GET(DT_NODELABEL(modem_no_shutdown));
static const struct device *const modem_slow = DEVICE_DT_GET(DT_NODELABEL(modem_slow));
static const struct device *const modem_shutdown_pulse =
	DEVICE_DT_GET(DT_NODELABEL(modem_shutdown_pulse));

static const struct gpio_dt_spec status_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(modem_status), mdm_status_gpios);
static const struct gpio_dt_spec wake_gpio =
	GPIO_DT_SPEC_GET(DT_NODELABEL(modem_status), mdm_wake_gpios);

enum gpio_role {
	GPIO_ROLE_POWER,
	GPIO_ROLE_RESET,
};

/* A level change on a monitored pin, and the state of the link when it happened */
struct gpio_edge {
	enum gpio_role role;
	int value;
	enum test_backend_state state;
	int64_t ticks;
};

K_MSGQ_DEFINE(gpio_edges, sizeof(struct gpio_edge), 16, 4);

static struct {
	const struct device *dev;
	struct gpio_callback cb;
	int last[2];
	bool overflow;
} monitor;

static const char *const gpio_role_names[] = {
	[GPIO_ROLE_POWER] = "power",
	[GPIO_ROLE_RESET] = "reset",
};

static void gpio_monitor_record(enum gpio_role role, const struct gpio_dt_spec *spec)
{
	struct gpio_edge edge = {
		.role = role,
		.value = gpio_emul_output_get_dt(spec),
		.state = test_backend_state(monitor.dev),
		.ticks = k_uptime_ticks(),
	};

	if (edge.value == monitor.last[role]) {
		return;
	}
	monitor.last[role] = edge.value;
	/* Runs on the driver's thread, so leave asserting to the test thread */
	if (k_msgq_put(&gpio_edges, &edge, K_NO_WAIT) != 0) {
		monitor.overflow = true;
	}
}

/* The emulated GPIO controller fires callbacks synchronously on output changes, so every
 * level the driver drives is seen, however short the pulse.
 */
static void gpio_monitor_handler(const struct device *port, struct gpio_callback *cb,
				 gpio_port_pins_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	gpio_monitor_record(GPIO_ROLE_POWER, test_backend_power_gpio(monitor.dev));
	gpio_monitor_record(GPIO_ROLE_RESET, test_backend_reset_gpio(monitor.dev));
}

static void gpio_monitor_start(const struct device *dev)
{
	const struct gpio_dt_spec *power_gpio = test_backend_power_gpio(dev);
	const struct gpio_dt_spec *reset_gpio = test_backend_reset_gpio(dev);

	/* Start every test from released lines so the first recorded edge is the driver's */
	zassert_ok(gpio_pin_configure_dt(power_gpio, GPIO_OUTPUT_INACTIVE));
	zassert_ok(gpio_pin_configure_dt(reset_gpio, GPIO_OUTPUT_INACTIVE));

	monitor.dev = dev;
	monitor.last[GPIO_ROLE_POWER] = 0;
	monitor.last[GPIO_ROLE_RESET] = 0;
	monitor.overflow = false;
	k_msgq_purge(&gpio_edges);

	gpio_init_callback(&monitor.cb, gpio_monitor_handler,
			   BIT(power_gpio->pin) | BIT(reset_gpio->pin));
	zassert_ok(gpio_add_callback_dt(reset_gpio, &monitor.cb));
}

static void gpio_monitor_stop(void)
{
	if (monitor.dev == NULL) {
		return;
	}

	(void)gpio_remove_callback_dt(test_backend_reset_gpio(monitor.dev), &monitor.cb);
	monitor.dev = NULL;
}

/* Wait for the next edge, which must be @p role going to @p value in @p state.
 * Returns the uptime in ticks at which the edge happened.
 */
static int64_t expect_edge(enum gpio_role role, int value, enum test_backend_state state)
{
	struct gpio_edge edge;

	zassert_false(monitor.overflow, "GPIO edge queue overflowed");
	zassert_ok(k_msgq_get(&gpio_edges, &edge, K_SECONDS(1)), "timed out waiting for %s=%d",
		   gpio_role_names[role], value);
	zassert_equal(role, edge.role, "%s went to %d, expected %s=%d", gpio_role_names[edge.role],
		      edge.value, gpio_role_names[role], value);
	zassert_equal(value, edge.value, "%s went to %d, expected %d", gpio_role_names[role],
		      edge.value, value);
	zassert_equal(state, edge.state, "%s went to %d in state %d, expected state %d",
		      gpio_role_names[role], value, edge.state, state);
	return edge.ticks;
}

/* Expect @p role to be asserted and released again, both in @p state */
static void expect_pulse(enum gpio_role role, enum test_backend_state state)
{
	expect_edge(role, 1, state);
	expect_edge(role, 0, state);
}

/* Expect @p role to be asserted for @p duration_ms and released again, both in @p state */
static void expect_timed_pulse(enum gpio_role role, enum test_backend_state state,
			       uint32_t duration_ms)
{
	int64_t asserted = expect_edge(role, 1, state);
	int64_t released = expect_edge(role, 0, state);
	int64_t held_ms = k_ticks_to_ms_floor64(released - asserted);

	zassert_between_inclusive(held_ms, duration_ms, duration_ms + PULSE_TOLERANCE_MS,
				  "%s held for %lld ms, expected %u ms", gpio_role_names[role],
				  (long long)held_ms, duration_ms);
}

/* Assert that neither pin changed since the last expected edge */
static void expect_no_edge(void)
{
	struct gpio_edge edge;

	zassert_false(monitor.overflow, "GPIO edge queue overflowed");
	if (k_msgq_get(&gpio_edges, &edge, K_NO_WAIT) == 0) {
		zassert_unreachable("unexpected %s=%d in state %d", gpio_role_names[edge.role],
				    edge.value, edge.state);
	}
}

static int64_t boot_modem(const struct device *dev)
{
	int64_t start;

	modem_reset_state(dev);
	gpio_monitor_start(dev);

	start = k_uptime_get();
	zassert_ok(modem_cellular_init(dev), "failed to reinitialize %s", dev->name);
	return start;
}

ZTEST(modem_cellular_gpio, test_hold_on_suspend)
{
	boot_modem(modem_hold);

	/* Held through init, released before the power key and the UART */
	expect_edge(GPIO_ROLE_RESET, 1, TEST_BACKEND_STATE_OFF);
	expect_edge(GPIO_ROLE_RESET, 0, TEST_BACKEND_STATE_OFF);
	expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	expect_no_edge();

	/* Reasserted on suspend */
	zassert_ok(modem_cellular_pm_action(modem_hold, PM_DEVICE_ACTION_SUSPEND),
		   "suspend failed");
	expect_edge(GPIO_ROLE_RESET, 1, TEST_BACKEND_STATE_AT);
	expect_no_edge();

	/* Released again on resume, before the power key and the UART */
	zassert_ok(modem_cellular_pm_action(modem_hold, PM_DEVICE_ACTION_RESUME), "resume failed");
	expect_edge(GPIO_ROLE_RESET, 0, TEST_BACKEND_STATE_OFF);
	expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	expect_no_edge();
}

ZTEST(modem_cellular_gpio, test_toggle_on_resume)
{
	boot_modem(modem_resume);

	expect_pulse(GPIO_ROLE_RESET, TEST_BACKEND_STATE_OFF);
	expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	expect_no_edge();

	/* Untouched on suspend */
	zassert_ok(modem_cellular_pm_action(modem_resume, PM_DEVICE_ACTION_SUSPEND),
		   "suspend failed");
	expect_no_edge();

	/* Pulsed again on resume, before the power key and the UART */
	zassert_ok(modem_cellular_pm_action(modem_resume, PM_DEVICE_ACTION_RESUME),
		   "resume failed");
	expect_pulse(GPIO_ROLE_RESET, TEST_BACKEND_STATE_OFF);
	expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	expect_no_edge();
}

/* The power key is only pressed once the vendor's reset to power on delay has elapsed */
ZTEST(modem_cellular_gpio, test_reset_power_on_delay)
{
	int64_t released;
	int64_t pressed;
	int64_t delay_ms;

	boot_modem(modem_slow);

	expect_edge(GPIO_ROLE_RESET, 1, TEST_BACKEND_STATE_OFF);
	released = expect_edge(GPIO_ROLE_RESET, 0, TEST_BACKEND_STATE_OFF);
	pressed = expect_edge(GPIO_ROLE_POWER, 1, TEST_BACKEND_STATE_OFF);
	delay_ms = k_ticks_to_ms_floor64(pressed - released);
	zassert_true(delay_ms >= SLOW_RESET_POWER_ON_DELAY_MS,
		     "power key pressed %lld ms after reset released", (long long)delay_ms);
	expect_edge(GPIO_ROLE_POWER, 0, TEST_BACKEND_STATE_OFF);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	expect_no_edge();
}

ZTEST(modem_cellular_gpio, test_toggle_on_recovery)
{
	boot_modem(modem_recovery);

	/* Untouched on boot */
	expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	expect_no_edge();
	ok(TEST_BACKEND_PIPE_UART);

	/* Fail the init script to push the state machine into recovery */
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
	respond_error(TEST_BACKEND_PIPE_UART);

	expect_pulse(GPIO_ROLE_RESET, TEST_BACKEND_STATE_AT);
	expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_AT);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	expect_no_edge();
}

ZTEST(modem_cellular_gpio, test_autostarts_ready_message)
{
	struct test_backend_line line;
	int64_t start = boot_modem(modem_autostart);

	/* No AT commands until the modem reports it is ready */
	zassert_false(test_backend_wait_for_line(&line, K_MSEC(100)), "'%s' sent before ready",
		      line.data);
	zassert_equal(TEST_BACKEND_STATE_AT, test_backend_state(modem_autostart),
		      "boot stopped in state %d", test_backend_state(modem_autostart));
	test_backend_respond(TEST_BACKEND_PIPE_UART, "Ready\r");

	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	zassert_true(k_uptime_delta(&start) < AUTOSTART_STARTUP_TIME_MS,
		     "ready message did not cut the startup wait short");
	expect_no_edge();
}

ZTEST(modem_cellular_gpio, test_autostarts_ready_timeout)
{
	int64_t start = boot_modem(modem_autostart);
	int64_t elapsed;

	/* Without a ready message the full startup time elapses before AT commands */
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	elapsed = k_uptime_delta(&start);
	zassert_true(elapsed >= AUTOSTART_STARTUP_TIME_MS,
		     "AT commands sent %lld ms after boot, before startup time elapsed",
		     (long long)elapsed);

	/* Autostarting modems go straight to waiting for the modem to come up */
	expect_no_edge();
}

static void set_modem_status(int value)
{
	zassert_ok(gpio_pin_configure_dt(&status_gpio, GPIO_INPUT));
	zassert_ok(gpio_emul_input_set_dt(&status_gpio, value));
}

/* The rest of a power cycle, once the power key was pressed to switch the modem off: the
 * status line follows the modem, as on hardware, and the UART stays closed
 */
static void expect_power_cycle_rest(void)
{
	set_modem_status(0);
	expect_edge(GPIO_ROLE_POWER, 0, TEST_BACKEND_STATE_OFF);
	expect_edge(GPIO_ROLE_POWER, 1, TEST_BACKEND_STATE_OFF);
	set_modem_status(1);
	expect_edge(GPIO_ROLE_POWER, 0, TEST_BACKEND_STATE_OFF);
}

/* A modem the status line reports powered but that does not respond is power cycled: the
 * power key switches it off, then on again
 */
static void expect_power_cycle(void)
{
	expect_edge(GPIO_ROLE_POWER, 1, TEST_BACKEND_STATE_OFF);
	expect_power_cycle_rest();
}

ZTEST(modem_cellular_gpio, test_status_unpowered)
{
	set_modem_status(0);
	boot_modem(modem_status);

	expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	expect_no_edge();
}

ZTEST(modem_cellular_gpio, test_status_powered)
{
	set_modem_status(1);
	boot_modem(modem_status);

	/* Pulsing the power key would turn the running modem off */
	advance_to(modem_status, BOOT_DLCI1_SETUP);
	expect_no_edge();
}

ZTEST(modem_cellular_gpio, test_status_powered_unresponsive)
{
	int64_t start;

	set_modem_status(1);
	boot_modem(modem_status);

	advance_to(modem_status, BOOT_INIT);
	expect_no_edge();

	/* The modem is powered but does not respond, e.g. still in CMUX mode, so power cycle
	 * it without the recovery backoff
	 */
	start = k_uptime_get();
	respond_error(TEST_BACKEND_PIPE_UART);
	expect_edge(GPIO_ROLE_POWER, 1, TEST_BACKEND_STATE_OFF);
	zassert_true(k_uptime_delta(&start) < CONFIG_MODEM_CELLULAR_RECOVERY_BACKOFF_MS,
		     "recovery was entered");
	expect_power_cycle_rest();
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	zassert_equal(modem_power_up_baudrate(modem_status), uart_baudrate(modem_status),
		      "UART baudrate was not restored on power up");
	expect_no_edge();
}

/* A restart of the still powered modem power cycles it, then configures the baudrate from the
 * original
 */
ZTEST(modem_cellular_gpio, test_status_powered_restart)
{
	set_modem_status(1);
	boot_modem(modem_status);
	advance_to(modem_status, BOOT_LINK_UP);

	/* Spend the periodic script budget to restart the still powered modem */
	for (int i = 0; i < CONFIG_MODEM_CELLULAR_MAX_SCRIPT_FAILURES; i++) {
		expect_line(TEST_BACKEND_PIPE_DLCI1, MODEM_CELLULAR_TEST_PERIODIC_CMD);
		respond_error(TEST_BACKEND_PIPE_DLCI1);
	}
	expect_power_cycle();
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	zassert_equal(modem_power_up_baudrate(modem_status), uart_baudrate(modem_status),
		      "UART baudrate was not restored on power up");
	expect_no_edge();
}

/* A powered modem that never responds is power cycled on every recovery, and the recoveries
 * still run out
 */
ZTEST(modem_cellular_gpio, test_status_powered_recoveries_run_out)
{
	set_modem_status(1);
	boot_modem(modem_status);
	advance_to(modem_status, BOOT_INIT);

	/* The first failure power cycles the modem, every later one is a recovery */
	respond_error(TEST_BACKEND_PIPE_UART);
	expect_power_cycle();
	for (int i = 0; i < CONFIG_MODEM_CELLULAR_MAX_RECOVERIES; i++) {
		expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
		ok(TEST_BACKEND_PIPE_UART);
		expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
		respond_error(TEST_BACKEND_PIPE_UART);
		expect_power_cycle();
	}
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
	respond_error(TEST_BACKEND_PIPE_UART);

	expect_state(modem_status, TEST_BACKEND_STATE_OFF);
	expect_no_edge();
}

/* A status line that stays asserted after the power key: every restart ends in a recovery, so
 * the recoveries still run out
 */
ZTEST(modem_cellular_gpio, test_status_stuck_recoveries_run_out)
{
	set_modem_status(1);
	boot_modem(modem_status);
	advance_to(modem_status, BOOT_INIT);

	respond_error(TEST_BACKEND_PIPE_UART);
	for (int i = 0; i <= CONFIG_MODEM_CELLULAR_MAX_RECOVERIES; i++) {
		expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF);
		expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
		ok(TEST_BACKEND_PIPE_UART);
		expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
		respond_error(TEST_BACKEND_PIPE_UART);
	}

	expect_state(modem_status, TEST_BACKEND_STATE_OFF);
	expect_no_edge();
}

/* A recovery power cycles a powered modem also when it autostarts */
ZTEST(modem_cellular_gpio, test_status_autostart_recovery)
{
	set_modem_status(1);
	boot_modem(modem_autostart_status);
	advance_to(modem_autostart_status, BOOT_INIT);
	expect_no_edge();

	respond_error(TEST_BACKEND_PIPE_UART);
	expect_power_cycle();
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	expect_no_edge();
}

/* A suspend during the power cycle of a restart completes, and the modem stays off */
ZTEST(modem_cellular_gpio, test_status_suspend_during_restart)
{
	set_modem_status(1);
	boot_modem(modem_status);
	advance_to(modem_status, BOOT_INIT);

	respond_error(TEST_BACKEND_PIPE_UART);
	expect_edge(GPIO_ROLE_POWER, 1, TEST_BACKEND_STATE_OFF);
	start_suspend(modem_status);
	set_modem_status(0);
	expect_edge(GPIO_ROLE_POWER, 0, TEST_BACKEND_STATE_OFF);
	finish_suspend(modem_status);
	k_msleep(STATUS_SHUTDOWN_TIME_MS);
	expect_no_edge();
}

static K_SEM_DEFINE(workq_release, 0, 1);
static K_SEM_DEFINE(workq_passed, 0, 1);

static void workq_hold_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	/* Bounded, so that a failing test cannot block the system workqueue for good */
	(void)k_sem_take(&workq_release, K_SECONDS(1));
}

static void workq_mark_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	k_sem_give(&workq_passed);
}

static K_WORK_DEFINE(workq_hold, workq_hold_handler);
static K_WORK_DEFINE(workq_mark, workq_mark_handler);

/* A suspend queued right after the poll that ends the power-off of a restart completes, and
 * the next resume gets the full recovery budget
 */
ZTEST(modem_cellular_gpio, test_status_suspend_queued_after_restart)
{
	int prio = k_thread_priority_get(k_current_get());

	set_modem_status(0);
	boot_modem(modem_status);
	expect_edge(GPIO_ROLE_POWER, 1, TEST_BACKEND_STATE_OFF);
	set_modem_status(1);
	expect_edge(GPIO_ROLE_POWER, 0, TEST_BACKEND_STATE_OFF);

	/* A recovery restarts the powered modem: the power key switches it off */
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
	respond_error(TEST_BACKEND_PIPE_UART);
	expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF);

	/* Hold the workqueue until the status poll is due, then queue the suspend right behind
	 * that poll
	 */
	set_modem_status(0);
	k_thread_priority_set(k_current_get(), K_HIGHEST_THREAD_PRIO);
	k_work_submit(&workq_hold);
	k_msleep(STATUS_SHUTDOWN_TIME_MS);
	k_work_submit(&workq_mark);
	k_sem_give(&workq_release);
	zassert_ok(k_sem_take(&workq_passed, K_SECONDS(1)));
	zassert_ok(modem_cellular_pm_action(modem_status, PM_DEVICE_ACTION_SUSPEND));
	k_thread_priority_set(k_current_get(), prio);

	k_msleep(STATUS_SHUTDOWN_TIME_MS);
	expect_no_edge();

	zassert_ok(modem_cellular_pm_action(modem_status, PM_DEVICE_ACTION_RESUME));
	expect_edge(GPIO_ROLE_POWER, 1, TEST_BACKEND_STATE_OFF);
	set_modem_status(1);
	expect_edge(GPIO_ROLE_POWER, 0, TEST_BACKEND_STATE_OFF);
	for (int i = 0; i < CONFIG_MODEM_CELLULAR_MAX_RECOVERIES; i++) {
		expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
		ok(TEST_BACKEND_PIPE_UART);
		expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
		respond_error(TEST_BACKEND_PIPE_UART);
		expect_power_cycle();
	}
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
	respond_error(TEST_BACKEND_PIPE_UART);

	expect_state(modem_status, TEST_BACKEND_STATE_OFF);
	expect_no_edge();
}

/* Suspended during the init script the modem stays powered at the new baudrate, so a resume
 * that finds it still powered keeps that baudrate
 */
ZTEST(modem_cellular_gpio, test_status_powered_resume_keeps_baudrate)
{
	set_modem_status(1);
	boot_modem(modem_status);
	advance_to(modem_status, BOOT_INIT);

	start_suspend(modem_status);
	finish_suspend(modem_status);
	zassert_ok(modem_cellular_pm_action(modem_status, PM_DEVICE_ACTION_RESUME));

	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	zassert_equal(DT_PROP(DT_NODELABEL(modem_status), target_baudrate),
		      uart_baudrate(modem_status),
		      "baudrate script sent at the original baudrate");
	expect_no_edge();
	ok(TEST_BACKEND_PIPE_UART);

	/* The original baudrate is still restored when the modem is power cycled */
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
	respond_error(TEST_BACKEND_PIPE_UART);
	expect_power_cycle();
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	zassert_equal(modem_power_up_baudrate(modem_status), uart_baudrate(modem_status),
		      "UART baudrate was not restored on power up");
	expect_no_edge();
}

/* Parking after exhausted recoveries leaves a modem that never responded at the new baudrate,
 * so a resume that finds it still powered restores the original baudrate
 */
ZTEST(modem_cellular_gpio, test_status_powered_resume_after_exhausted_recoveries)
{
	set_modem_status(1);
	boot_modem(modem_status);
	advance_to(modem_status, BOOT_INIT);

	/* The first failure power cycles the modem, every later one is a recovery */
	respond_error(TEST_BACKEND_PIPE_UART);
	expect_power_cycle();
	for (int i = 0; i <= CONFIG_MODEM_CELLULAR_MAX_RECOVERIES; i++) {
		expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
		ok(TEST_BACKEND_PIPE_UART);
		expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
		respond_error(TEST_BACKEND_PIPE_UART);
	}
	expect_state(modem_status, TEST_BACKEND_STATE_OFF);
	/* Recovery power cycles, and the power-off that parks the modem, are covered elsewhere */
	k_msleep(50);
	k_msgq_purge(&gpio_edges);

	zassert_ok(modem_cellular_pm_action(modem_status, PM_DEVICE_ACTION_RESUME));
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	zassert_equal(modem_power_up_baudrate(modem_status), uart_baudrate(modem_status),
		      "baudrate script sent at the new baudrate");
	expect_no_edge();
}

ZTEST(modem_cellular_gpio, test_shutdown_script_failure)
{
	boot_modem(modem);
	expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF);
	advance_to(modem, BOOT_DLCI2_SETUP);

	start_suspend(modem);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SHUTDOWN_CMD);
	expect_no_edge();

	/* Software shutdown failed, fall back to the power key */
	respond_error(TEST_BACKEND_PIPE_UART);
	expect_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF);
	finish_suspend(modem);
	expect_no_edge();
}

/* The modem switched off on the shutdown command but its reply was lost: the power key would
 * toggle it back on, so it is left alone as the status line reports it off
 */
ZTEST(modem_cellular_gpio, test_status_shutdown_reply_lost)
{
	set_modem_status(1);
	boot_modem(modem_status);
	advance_to(modem_status, BOOT_DLCI2_SETUP);
	expect_no_edge();

	start_suspend(modem_status);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SHUTDOWN_CMD);
	set_modem_status(0);
	respond_error(TEST_BACKEND_PIPE_UART);
	finish_suspend(modem_status);
	expect_no_edge();
}

/* The modem acknowledged the shutdown command before switching off: the status line is polled
 * until it reports the modem off, with the wake line released
 */
ZTEST(modem_cellular_gpio, test_status_shutdown_polled)
{
	set_modem_status(1);
	boot_modem(modem_status);
	advance_to(modem_status, BOOT_DLCI2_SETUP);
	zassert_equal(1, gpio_emul_output_get_dt(&wake_gpio), "wake line not asserted");

	start_suspend(modem_status);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SHUTDOWN_CMD);
	ok(TEST_BACKEND_PIPE_UART);

	/* Still powered across more than one poll */
	k_msleep(STATUS_SHUTDOWN_TIME_MS / 2);
	expect_suspend_pending();
	zassert_equal(0, gpio_emul_output_get_dt(&wake_gpio), "wake line held during power-off");
	set_modem_status(0);
	finish_suspend(modem_status);
	expect_no_edge();
}

/* The status line never reports the modem off: the power-off ends at the shutdown time */
ZTEST(modem_cellular_gpio, test_status_shutdown_deadline)
{
	int64_t start;

	set_modem_status(1);
	boot_modem(modem_status);
	advance_to(modem_status, BOOT_DLCI2_SETUP);

	start_suspend(modem_status);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SHUTDOWN_CMD);
	start = k_uptime_get();
	ok(TEST_BACKEND_PIPE_UART);

	finish_suspend(modem_status);
	zassert_true(k_uptime_delta(&start) >= STATUS_SHUTDOWN_TIME_MS,
		     "power-off finished before the shutdown time");
	expect_no_edge();
}

ZTEST(modem_cellular_gpio, test_no_shutdown_script)
{
	boot_modem(modem_no_shutdown);
	expect_timed_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF, NO_SHUTDOWN_POWER_PULSE_MS);
	advance_to(modem_no_shutdown, BOOT_DLCI2_SETUP);

	/* Powered down with the power key alone, held as long as for power on by default */
	start_suspend(modem_no_shutdown);
	expect_timed_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF, NO_SHUTDOWN_POWER_PULSE_MS);
	finish_suspend(modem_no_shutdown);
	expect_no_edge();
	expect_no_line(K_MSEC(100));
}

ZTEST(modem_cellular_gpio, test_shutdown_power_pulse_duration)
{
	boot_modem(modem_shutdown_pulse);

	/* Power on is unaffected by the shutdown pulse duration */
	expect_timed_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF, SHUTDOWN_PULSE_POWER_PULSE_MS);
	advance_to(modem_shutdown_pulse, BOOT_DLCI2_SETUP);

	/* Power off holds the power key for the shutdown pulse duration */
	start_suspend(modem_shutdown_pulse);
	expect_timed_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF,
			   SHUTDOWN_PULSE_SHUTDOWN_PULSE_MS);
	finish_suspend(modem_shutdown_pulse);
	expect_no_edge();

	/* Powering on again uses the power on duration */
	zassert_ok(modem_cellular_pm_action(modem_shutdown_pulse, PM_DEVICE_ACTION_RESUME),
		   "resume failed");
	expect_timed_pulse(GPIO_ROLE_POWER, TEST_BACKEND_STATE_OFF, SHUTDOWN_PULSE_POWER_PULSE_MS);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	expect_no_edge();
}

static void gpio_after(void *fixture)
{
	modem_test_after(fixture);
	gpio_monitor_stop();
}

ZTEST_SUITE(modem_cellular_gpio, NULL, modem_test_setup, modem_test_before, gpio_after, NULL);
