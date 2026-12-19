/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * An nRF93M1 on an emulated UART, with its power key on an emulated GPIO. A
 * stand-in follows the power key as the nRF93M1 datasheet describes it (Power
 * On and Off): held for at least 10 ms while the module is off, the module
 * starts, and held for at least 650 ms while it is on, it powers down.
 * Observe the GPIO edges synchronously so the state at the suspended event
 * includes the preceding key release.
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/cellular.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/modem/modem_cellular.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/ztest.h>

#define MODEM_NODE DT_NODELABEL(modem)

#define START_PRESS_MS 10
#define STOP_PRESS_MS  650

static const struct device *const modem = DEVICE_DT_GET(MODEM_NODE);
static const struct device *const uart = DEVICE_DT_GET(DT_BUS(MODEM_NODE));
static const struct gpio_dt_spec power_key = GPIO_DT_SPEC_GET(MODEM_NODE, mdm_power_gpios);

static bool powered;
static bool powered_at_suspend;
static bool startup_timeout_queued;
static int64_t power_on_at;
static int64_t power_off_at;
static K_SEM_DEFINE(suspended_sem, 0, 1);

static void key_changed(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins)
{
	static int64_t pressed_at;
	static bool pressed;
	const int level = gpio_emul_output_get_dt(&power_key);
	const bool active = (level == 1) != ((power_key.dt_flags & GPIO_ACTIVE_LOW) != 0);
	const int64_t now = k_uptime_get();

	if (active == pressed) {
		return;
	}
	pressed = active;
	if (active) {
		pressed_at = now;
		return;
	}

	if (powered) {
		if (now - pressed_at >= STOP_PRESS_MS) {
			powered = false;
			power_off_at = pressed_at;
		}
	} else {
		powered = now - pressed_at >= START_PRESS_MS;
		power_on_at = now;
	}
}

static void cellular_event_handler(const struct device *dev, enum cellular_event event,
				   const void *payload, void *user_data)
{
	if (event == CELLULAR_EVENT_MODEM_SUSPENDED) {
		powered_at_suspend = powered;
		k_sem_give(&suspended_sem);
	}
}

static void resume_modem(void)
{
	powered = false;
	k_sem_reset(&suspended_sem);
	power_off_at = 0;
	(void)uart_emul_flush_tx_data(uart);
	zassert_ok(pm_device_runtime_get(modem));
}

static void suspend_in(enum modem_cellular_state expected)
{
	const struct modem_cellular_data *data = modem->data;

	zassert_equal(data->state, expected, "in state %d, expected %d", data->state, expected);
	zassert_ok(pm_device_runtime_put(modem));
	zassert_ok(k_sem_take(&suspended_sem, K_SECONDS(1)), "no suspended event");
	zassert_false(powered_at_suspend, "still powered at suspended event");
	zassert_true(power_off_at > 0, "no completed power-off pulse");
}

ZTEST(suspend_during_start, test_suspend_during_power_on_pulse)
{
	resume_modem();
	k_msleep(50);
	suspend_in(MODEM_CELLULAR_STATE_POWER_ON_PULSE);
}

ZTEST(suspend_during_start, test_suspend_while_awaiting_power_on)
{
	const struct modem_cellular_config *config = modem->config;

	resume_modem();
	k_msleep(1000);
	suspend_in(MODEM_CELLULAR_STATE_AWAIT_POWER_ON);
	zassert_true(power_off_at - power_on_at >= config->vendor->common->startup_time_ms,
		     "power key pressed before startup timeout");
}

static void send_ready(struct k_work *work)
{
	static const uint8_t ready[] = "\r\nRDY\r\n";

	(void)uart_emul_put_rx_data(uart, ready, sizeof(ready) - 1);
}

ZTEST(suspend_during_start, test_ready_while_suspend_pending)
{
	static K_WORK_DELAYABLE_DEFINE(ready_work, send_ready);
	int64_t request;

	resume_modem();
	k_msleep(1000);
	request = k_uptime_get();
	/* The PM call blocks, so send RDY from work while it waits. */
	zassert_equal(k_work_schedule(&ready_work, K_MSEC(800)), 1);
	suspend_in(MODEM_CELLULAR_STATE_AWAIT_POWER_ON);
	zassert_between_inclusive(power_off_at - request, 800, 1200,
				  "expected power-off on RDY");
}

static void send_ready_with_startup_timeout_queued(struct k_work *work)
{
	struct modem_cellular_data *data = modem->data;
	k_ticks_t remaining = k_work_delayable_remaining_get(&data->timeout_work);

	/* Keep the system workqueue occupied until the startup timeout work is queued. */
	k_sleep(K_TICKS(remaining + 1));
	startup_timeout_queued =
		(k_work_delayable_busy_get(&data->timeout_work) & K_WORK_QUEUED) != 0;
	/* The timeout work runs first, adding TIMEOUT behind RDY in the event queue. */
	modem_cellular_chat_on_modem_ready(NULL, NULL, 0, data);
}

ZTEST(suspend_during_start, test_ready_races_startup_timeout)
{
	static K_WORK_DELAYABLE_DEFINE(ready_work, send_ready_with_startup_timeout_queued);
	const struct modem_cellular_data *data = modem->data;
	const k_ticks_t lead_ticks = k_ms_to_ticks_ceil64(50);
	k_ticks_t remaining;

	startup_timeout_queued = false;
	resume_modem();
	k_msleep(1000);
	remaining = k_work_delayable_remaining_get(&data->timeout_work);
	zassert_true(remaining > lead_ticks);
	zassert_equal(k_work_schedule(&ready_work, K_TICKS(remaining - lead_ticks)), 1);
	suspend_in(MODEM_CELLULAR_STATE_AWAIT_POWER_ON);
	zassert_true(startup_timeout_queued, "startup timeout work did not queue before RDY");
}

static void start_baudrate_script(void)
{
	resume_modem();
	k_msleep(1000);
	send_ready(NULL);
	k_msleep(50);
}

ZTEST(suspend_during_start, test_suspend_during_baudrate_script)
{
	start_baudrate_script();
	suspend_in(MODEM_CELLULAR_STATE_SET_BAUDRATE);
}

static void complete_baudrate_script(void)
{
	static const uint8_t ok[] = "\r\nOK\r\n";

	start_baudrate_script();
	/* Acknowledge ATE0 and AT+IPR, leaving the baudrate delay pending. */
	for (int i = 0; i < 2; i++) {
		zassert_true(uart_emul_flush_tx_data(uart) > 0);
		zassert_equal(uart_emul_put_rx_data(uart, ok, sizeof(ok) - 1), sizeof(ok) - 1);
		k_msleep(50);
	}
}

ZTEST(suspend_during_start, test_suspend_during_baudrate_delay)
{
	complete_baudrate_script();
	suspend_in(MODEM_CELLULAR_STATE_SET_BAUDRATE);
}

ZTEST(suspend_during_start, test_suspend_during_init_script)
{
	complete_baudrate_script();
	k_msleep(350);
	suspend_in(MODEM_CELLULAR_STATE_RUN_INIT_SCRIPT);
}

static void *suspend_during_start_setup(void)
{
	static struct gpio_callback key_cb;

	zassert_true(device_is_ready(modem));
	gpio_init_callback(&key_cb, key_changed, BIT(power_key.pin));
	zassert_ok(gpio_add_callback_dt(&power_key, &key_cb));
	zassert_ok(cellular_set_callback(modem, CELLULAR_EVENT_MODEM_SUSPENDED,
					 cellular_event_handler, NULL));
	return NULL;
}

ZTEST_SUITE(suspend_during_start, NULL, suspend_during_start_setup, NULL, NULL, NULL);
