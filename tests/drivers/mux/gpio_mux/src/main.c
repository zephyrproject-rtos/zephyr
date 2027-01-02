/*
 * SPDX-FileCopyrightText: 2026 ecom GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * gpio-mux with enable-gpios-in-state: three chips share two select lines,
 * each has its own enable line. A gpio_emul output callback checks the lines
 * after every write in set(): enabled chips must only ever see the complete
 * old or the complete new route.
 */

#include <errno.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/mux.h>
#include <zephyr/ztest.h>

#define MUX      DT_NODELABEL(mux0)
#define CONSUMER DT_NODELABEL(mux_consumer)
#define NUM_SEL  DT_PROP_LEN(MUX, mux_gpios)
#define SEL_MASK BIT_MASK(NUM_SEL)

/* Route input sel through the chips in en */
#define STATE(en, sel) (((uint32_t)(en) << NUM_SEL) | (sel))

BUILD_ASSERT(DT_PROP(MUX, enable_gpios_in_state), "fixture must set enable-gpios-in-state");

/* Lines in state bit order: select lines, then enable lines */
static const struct gpio_dt_spec lines[] = {
	DT_FOREACH_PROP_ELEM_SEP(MUX, mux_gpios, GPIO_DT_SPEC_GET_BY_IDX, (,)),
	DT_FOREACH_PROP_ELEM_SEP(MUX, enable_gpios, GPIO_DT_SPEC_GET_BY_IDX, (,))
};

MUX_CONTROL_DT_SPEC_DEFINE(CONSUMER);

static const struct device *const mux_dev = MUX_CONTROL_DT_DEV_GET(CONSUMER);

static struct gpio_callback mon_cb;
static bool mon_active;
static uint32_t mon_from;
static uint32_t mon_to;
static uint32_t mon_writes;
static uint32_t mon_violations;

/* Asserted lines as a state value */
static uint32_t lines_get(void)
{
	uint32_t val = 0U;

	for (size_t i = 0; i < ARRAY_SIZE(lines); i++) {
		bool active_low = (lines[i].dt_flags & GPIO_ACTIVE_LOW) != 0U;

		if ((gpio_emul_output_get_dt(&lines[i]) == 1) != active_low) {
			val |= BIT(i);
		}
	}

	return val;
}

/* Only chips of route are enabled, and they see its select value */
static bool route_ok(uint32_t val, uint32_t route)
{
	return ((val & ~route & ~SEL_MASK) == 0U) && ((val & SEL_MASK) == (route & SEL_MASK));
}

static void mon_handler(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins)
{
	uint32_t val;

	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	if (!mon_active) {
		return;
	}

	val = lines_get();
	mon_writes++;

	/* Check that enable lines are down during transitions:
	 */
	if (((val & ~SEL_MASK) != 0U) && !route_ok(val, mon_from) && !route_ok(val, mon_to)) {
		mon_violations++;
	}
}

static void set_and_check(uint32_t state)
{
	const struct mux_control *ctrl = MUX_CONTROL_DT_GET(CONSUMER);
	uint32_t got;
	int ret;

	mon_from = lines_get();
	mon_to = state;
	mon_writes = 0U;
	mon_violations = 0U;

	mon_active = true;
	ret = mux_control_set(mux_dev, ctrl, state);
	mon_active = false;

	zassert_ok(ret, "set 0x%x failed", state);
	zassert_true(mon_writes > 0U, "monitor saw no GPIO writes");
	zassert_equal(mon_violations, 0U, "set 0x%x exposed an intermediate route", state);
	zassert_equal(lines_get(), state, "lines do not match 0x%x", state);
	zassert_ok(mux_state_get(mux_dev, ctrl, &got), "get failed");
	zassert_equal(got, state, "read back 0x%x, expected 0x%x", got, state);
}

ZTEST(gpio_mux_en_in_state, test_switch)
{
	set_and_check(STATE(BIT(0), 1)); /* connect chip 0 */
	set_and_check(STATE(BIT(0), 2)); /* other input */
	set_and_check(STATE(BIT(1), 2)); /* next chip */
	set_and_check(STATE(BIT(0), 2)); /* previous chip */
	set_and_check(STATE(BIT(2), 1)); /* other chip and input */
}

ZTEST(gpio_mux_en_in_state, test_out_of_range)
{
	set_and_check(STATE(BIT(0), 1));

	zassert_equal(
		mux_control_set(mux_dev, MUX_CONTROL_DT_GET(CONSUMER), BIT(ARRAY_SIZE(lines))),
		-EINVAL, "state above the enable bits should be rejected");
	zassert_equal(lines_get(), STATE(BIT(0), 1), "rejected set changed the lines");
}

ZTEST(gpio_mux_en_in_state, test_disconnect)
{
	const struct mux_control *ctrl = MUX_CONTROL_DT_GET(CONSUMER);
	uint32_t got;

	set_and_check(STATE(BIT(1), 2));

	zassert_ok(mux_control_disconnect(mux_dev, ctrl), "disconnect failed");
	zassert_equal(lines_get(), STATE(0, 2), "disconnect should only disable the chips");
	zassert_ok(mux_state_get(mux_dev, ctrl, &got), "get failed");
	zassert_equal(got, STATE(BIT(1), 2), "disconnect should keep the state");

	set_and_check(STATE(BIT(1), 2)); /* reconnect */
}

static void *suite_setup(void)
{
	gpio_port_pins_t pins = 0U;

	zassert_true(device_is_ready(mux_dev), "mux controller not ready");

	/* The fixture keeps all lines on one port */
	for (size_t i = 0; i < ARRAY_SIZE(lines); i++) {
		pins |= BIT(lines[i].pin);
	}

	gpio_init_callback(&mon_cb, mon_handler, pins);
	zassert_ok(gpio_add_callback(lines[0].port, &mon_cb), "adding the monitor failed");

	return NULL;
}

ZTEST_SUITE(gpio_mux_en_in_state, NULL, suite_setup, NULL, NULL, NULL);
