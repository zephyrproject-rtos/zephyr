/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_helpers.h"

#include <zephyr/device.h>
#include <zephyr/drivers/modem/modem_cellular.h>
#include <modem_cellular_test.h>
#include <zephyr/pm/device.h>
#include <zephyr/ztest.h>

static const struct device *const modem_multi_init = DEVICE_DT_GET(DT_NODELABEL(modem_multi_init));

/* Boot until the first init script has sent its command */
static void boot_to_first_init_script(void)
{
	modem_restart(modem_multi_init);
	advance_to(modem_multi_init, BOOT_INIT);
}

/* Answer the second and third init scripts, after the first has been answered */
static void answer_later_init_scripts(void)
{
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_MULTI_INIT_2_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_MULTI_INIT_3_CMD);
	ok(TEST_BACKEND_PIPE_UART);
}

/* Each script starts once the previous one completes, and CMUX only after the last */
ZTEST(modem_cellular_multi_init, test_scripts_run_in_order)
{
	boot_to_first_init_script();

	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_MULTI_INIT_2_CMD);
	expect_no_line(K_MSEC(100));
	zassert_equal(TEST_BACKEND_STATE_AT, test_backend_state(modem_multi_init),
		      "CMUX started before the init scripts completed");

	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_MULTI_INIT_3_CMD);
	expect_no_line(K_MSEC(100));
	zassert_equal(TEST_BACKEND_STATE_AT, test_backend_state(modem_multi_init),
		      "CMUX started before the init scripts completed");

	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_DLCI1, MODEM_CELLULAR_TEST_DLCI_SETUP_CMD);
}

/* The rest of the boot is unchanged by the init sequence being split */
ZTEST(modem_cellular_multi_init, test_boot)
{
	modem_restart(modem_multi_init);
	advance_to(modem_multi_init, BOOT_LINK_UP);
	suspend_and_shutdown(modem_multi_init);
}

/* A failure in a later script recovers the modem and runs the sequence again from the start */
ZTEST(modem_cellular_multi_init, test_later_script_failure_restarts_sequence)
{
	boot_to_first_init_script();

	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_MULTI_INIT_2_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_MULTI_INIT_3_CMD);
	respond_error(TEST_BACKEND_PIPE_UART);

	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	answer_later_init_scripts();
	expect_line(TEST_BACKEND_PIPE_DLCI1, MODEM_CELLULAR_TEST_DLCI_SETUP_CMD);
}

/* Resuming after a suspend part way through the sequence runs it again from the start */
ZTEST(modem_cellular_multi_init, test_resume_restarts_sequence)
{
	boot_to_first_init_script();

	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_MULTI_INIT_2_CMD);

	/* The suspend waits for the init scripts to finish, then runs the shutdown script */
	start_suspend(modem_multi_init);
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_MULTI_INIT_3_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SHUTDOWN_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	finish_suspend(modem_multi_init);
	expect_no_line(K_MSEC(100));

	zassert_ok(modem_cellular_pm_action(modem_multi_init, PM_DEVICE_ACTION_RESUME),
		   "resume failed");
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_SET_BAUDRATE_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	expect_line(TEST_BACKEND_PIPE_UART, MODEM_CELLULAR_TEST_INIT_CMD);
	ok(TEST_BACKEND_PIPE_UART);
	answer_later_init_scripts();
	expect_line(TEST_BACKEND_PIPE_DLCI1, MODEM_CELLULAR_TEST_DLCI_SETUP_CMD);
}

ZTEST_SUITE(modem_cellular_multi_init, NULL, modem_test_setup, modem_test_before, modem_test_after,
	    NULL);
