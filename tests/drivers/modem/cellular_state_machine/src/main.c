/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_helpers.h"

#include <zephyr/device.h>
#include <zephyr/drivers/modem/modem_cellular.h>
#include <modem_cellular_test.h>
#include <zephyr/modem/pipe.h>
#include <zephyr/modem/pipelink.h>
#include <zephyr/ztest.h>

#include <string.h>

BUILD_ASSERT(IS_ENABLED(CONFIG_MODEM_CHAT));
BUILD_ASSERT(IS_ENABLED(CONFIG_MODEM_PIPELINK));
BUILD_ASSERT(!IS_ENABLED(CONFIG_MODEM_CMUX));
BUILD_ASSERT(!IS_ENABLED(CONFIG_MODEM_PPP));
BUILD_ASSERT(!IS_ENABLED(CONFIG_MODEM_BACKEND_UART));

#define TARGET_BAUDRATE               DT_PROP(DT_ALIAS(modem), target_baudrate)
#define SLOW_TARGET_BAUDRATE          DT_PROP(DT_NODELABEL(modem_slow), target_baudrate)
#define COMMON_TARGET_BAUDRATE        DT_PROP(DT_NODELABEL(modem_common_baudrate), target_baudrate)
#define SLOW_BAUDRATE_UPDATE_DELAY_MS DT_PROP(DT_NODELABEL(modem_slow), baudrate_update_delay_ms)

static const struct device *const modem = DEVICE_DT_GET(DT_ALIAS(modem));
static const struct device *const modem_no_network = DEVICE_DT_GET(DT_NODELABEL(modem_no_network));
static const struct device *const modem_no_baudrate =
	DEVICE_DT_GET(DT_NODELABEL(modem_no_baudrate));
static const struct device *const modem_no_dlci_setup =
	DEVICE_DT_GET(DT_NODELABEL(modem_no_dlci_setup));
static const struct device *const modem_slow = DEVICE_DT_GET(DT_NODELABEL(modem_slow));
static const struct device *const modem_common_baudrate =
	DEVICE_DT_GET(DT_NODELABEL(modem_common_baudrate));

MODEM_PIPELINK_DT_DECLARE(DT_ALIAS(modem), user_pipe_0);
MODEM_PIPELINK_DT_DECLARE(DT_ALIAS(modem), user_pipe_1);

/* Answer the first periodic script and check the driver stays registered */
static void run_periodic_script(const struct device *dev)
{
	expect_line(TEST_BACKEND_PIPE_DLCI1, MODEM_CELLULAR_TEST_PERIODIC_CMD);
	ok(TEST_BACKEND_PIPE_DLCI1);
	expect_state(dev, TEST_BACKEND_STATE_LINK_UP);
}

ZTEST(modem_cellular_state_machine, test_boot_with_network_script)
{
	modem_restart(modem);
	advance_to(modem, BOOT_LINK_UP);
	zassert_equal(TARGET_BAUDRATE, uart_baudrate(modem),
		      "UART baudrate was not switched");

	run_periodic_script(modem);
	suspend_and_shutdown(modem);

	/* The modem powers up at its default baudrate, so the UART must be restored first */
	zassert_ok(modem_cellular_pm_action(modem, PM_DEVICE_ACTION_RESUME), "resume failed");
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	zassert_equal(modem_power_up_baudrate(modem), uart_baudrate(modem),
		      "UART baudrate was not restored on power up");
	ok(TEST_BACKEND_PIPE_UART);

	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
	zassert_equal(TARGET_BAUDRATE, uart_baudrate(modem),
		      "UART baudrate was not switched");
}

/* The init script waits for the modem to switch to the new baudrate */
ZTEST(modem_cellular_state_machine, test_baudrate_update_delay)
{
	int64_t start;
	int64_t elapsed;

	modem_restart(modem_slow);
	advance_to(modem_slow, BOOT_SET_BAUDRATE);

	start = k_uptime_get();
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
	elapsed = k_uptime_delta(&start);
	zassert_true(elapsed >= SLOW_BAUDRATE_UPDATE_DELAY_MS,
		     "init script sent %lld ms after the baudrate change",
		     (long long)elapsed);
	zassert_equal(SLOW_TARGET_BAUDRATE, uart_baudrate(modem_slow),
		      "UART baudrate was not switched");
}

/* A link that ended with a suspend, not through PPP dead, must keep the interface dormant
 * after the next dial until the modem is registered
 */
ZTEST(modem_cellular_state_machine, test_dormant_until_registered_after_suspend)
{
	modem_restart(modem_no_network);
	advance_to(modem_no_network, BOOT_LINK_UP);
	suspend_and_shutdown(modem_no_network);

	zassert_ok(modem_cellular_pm_action(modem_no_network, PM_DEVICE_ACTION_RESUME),
		   "resume failed");
	advance_to(modem_no_network, BOOT_DIAL);
	ok(TEST_BACKEND_PIPE_DLCI2);
	/* Dialled, not registered yet */
	expect_state(modem_no_network, TEST_BACKEND_STATE_DIALED);

	registered(TEST_BACKEND_PIPE_DLCI1);
	expect_state(modem_no_network, TEST_BACKEND_STATE_LINK_UP);
	suspend_and_shutdown(modem_no_network);
}

ZTEST(modem_cellular_state_machine, test_boot_without_network_script)
{
	modem_restart(modem_no_network);

	/* Dials straight after the APN script, then waits for registration */
	advance_to(modem_no_network, BOOT_LINK_UP);
	run_periodic_script(modem_no_network);
	suspend_and_shutdown(modem_no_network);
}

ZTEST(modem_cellular_state_machine, test_boot_without_set_baudrate_script)
{
	const uint32_t original = uart_baudrate(modem_no_baudrate);

	modem_restart(modem_no_baudrate);

	/* Boot goes straight to the init script and leaves the UART untouched */
	advance_to(modem_no_baudrate, BOOT_LINK_UP);
	zassert_equal(original, uart_baudrate(modem_no_baudrate), "UART baudrate changed");

	run_periodic_script(modem_no_baudrate);
	suspend_and_shutdown(modem_no_baudrate);
	zassert_equal(original, uart_baudrate(modem_no_baudrate), "UART baudrate changed");
}

/* The common baudrate script requests the instance's target baudrate */
ZTEST(modem_cellular_state_machine, test_boot_with_common_baudrate_script)
{
	modem_restart(modem_common_baudrate);

	expect_line(TEST_BACKEND_PIPE_UART, "ATE0");
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, "AT+IPR=" STRINGIFY(COMMON_TARGET_BAUDRATE));
	zassert_equal(modem_power_up_baudrate(modem_common_baudrate),
		      uart_baudrate(modem_common_baudrate), "UART baudrate switched early");
	ok(TEST_BACKEND_PIPE_UART);

	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
	zassert_equal(COMMON_TARGET_BAUDRATE, uart_baudrate(modem_common_baudrate),
		      "UART baudrate was not switched");
}

ZTEST(modem_cellular_state_machine, test_boot_without_dlci_setup_script)
{
	modem_restart(modem_no_dlci_setup);

	/* The APN command is the first line once the CMUX is up */
	advance_to(modem_no_dlci_setup, BOOT_LINK_UP);
	run_periodic_script(modem_no_dlci_setup);
	suspend_and_shutdown(modem_no_dlci_setup);
}

/* PPP may never report the link dead, so losing registration must not park the driver */
ZTEST(modem_cellular_state_machine, test_deregistration_without_ppp_dead)
{
	modem_restart(modem);
	advance_to(modem, BOOT_DEREGISTERED);

	/* PPP is released once the wait for it times out */
	expect_state(modem, TEST_BACKEND_STATE_CMUX);
	registered(TEST_BACKEND_PIPE_DLCI1);
	expect_line(TEST_BACKEND_PIPE_DLCI2, MODEM_CELLULAR_TEST_DIAL_CMD);
	ok(TEST_BACKEND_PIPE_DLCI2);
	expect_state(modem, TEST_BACKEND_STATE_LINK_UP);
}

/* User pipes are connected while the CMUX is up, each carrying its own DLCI */
ZTEST(modem_cellular_state_machine, test_user_pipes)
{
	static const char cmd[] = "AT+USER\r";
	const struct {
		struct modem_pipelink *link;
		enum test_backend_pipe_id pipe;
	} user_pipes[] = {
		{MODEM_PIPELINK_DT_GET(DT_ALIAS(modem), user_pipe_0), TEST_BACKEND_PIPE_USER3},
		{MODEM_PIPELINK_DT_GET(DT_ALIAS(modem), user_pipe_1), TEST_BACKEND_PIPE_USER4},
	};

	modem_restart(modem);
	advance_to(modem, BOOT_CMUX_PENDING);
	for (size_t i = 0; i < ARRAY_SIZE(user_pipes); i++) {
		zassert_false(modem_pipelink_is_connected(user_pipes[i].link),
			      "user pipe %zu connected before the CMUX", i);
	}

	test_backend_cmux_connect_finish(true);
	expect_line(TEST_BACKEND_PIPE_DLCI1, MODEM_CELLULAR_TEST_DLCI_SETUP_CMD);
	for (size_t i = 0; i < ARRAY_SIZE(user_pipes); i++) {
		struct modem_pipe *pipe = modem_pipelink_get_pipe(user_pipes[i].link);

		zassert_true(modem_pipelink_is_connected(user_pipes[i].link),
			     "user pipe %zu not connected", i);
		zassert_ok(modem_pipe_open(pipe, K_SECONDS(2)));
		zassert_true(test_backend_pipe_is_open(user_pipes[i].pipe));
		zassert_equal(strlen(cmd),
			      modem_pipe_transmit(pipe, (const uint8_t *)cmd, strlen(cmd)));
		expect_line(user_pipes[i].pipe, "AT+USER");
	}

	ok(TEST_BACKEND_PIPE_DLCI1);
	suspend_and_shutdown(modem);
	for (size_t i = 0; i < ARRAY_SIZE(user_pipes); i++) {
		zassert_false(modem_pipelink_is_connected(user_pipes[i].link),
			      "user pipe %zu still connected after suspend", i);
	}
}

/* Halting the driver disconnects the user pipes, as the idle state does */
ZTEST(modem_cellular_state_machine, test_user_pipes_halt)
{
	struct modem_pipelink *const links[] = {
		MODEM_PIPELINK_DT_GET(DT_ALIAS(modem), user_pipe_0),
		MODEM_PIPELINK_DT_GET(DT_ALIAS(modem), user_pipe_1),
	};

	modem_restart(modem);
	advance_to(modem, BOOT_DLCI1_SETUP);
	for (size_t i = 0; i < ARRAY_SIZE(links); i++) {
		zassert_true(modem_pipelink_is_connected(links[i]), "user pipe %zu not connected",
			     i);
	}

	modem_cellular_ztest_halt(modem);
	for (size_t i = 0; i < ARRAY_SIZE(links); i++) {
		zassert_false(modem_pipelink_is_connected(links[i]),
			      "user pipe %zu still connected after halt", i);
	}
}

ZTEST_SUITE(modem_cellular_state_machine, NULL, modem_test_setup, modem_test_before,
	    modem_test_after, NULL);
