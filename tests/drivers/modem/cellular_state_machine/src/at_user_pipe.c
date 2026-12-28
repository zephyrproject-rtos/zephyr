/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "modem_cellular_test.h"
#include "test_helpers.h"

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/modem/at/user_pipe.h>
#include <zephyr/modem/chat.h>
#include <zephyr/ztest.h>

BUILD_ASSERT(CONFIG_MODEM_AT_USER_PIPE_IDX == 0, "user pipe 0 is carried by USER3");

static const struct device *const modem = DEVICE_DT_GET(DT_ALIAS(modem));

static uint8_t chat_receive_buf[128];
static uint8_t *chat_argv[8];
static struct modem_chat chat;

static K_THREAD_STACK_DEFINE(claim_stack, 2048);
static struct k_thread claim_thread;
static int claim_ret;

static void claim_entry(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	claim_ret = modem_at_user_pipe_claim(&chat, K_SECONDS(1));
}

/* Claim from a separate thread, as the claim blocks while the setup script runs */
static void start_claim(void)
{
	claim_ret = -EINPROGRESS;
	k_thread_create(&claim_thread, claim_stack, K_THREAD_STACK_SIZEOF(claim_stack), claim_entry,
			NULL, NULL, NULL, CONFIG_ZTEST_THREAD_PRIORITY - 1, 0, K_NO_WAIT);
}

/* Wait for the claim started by start_claim() and return its result */
static int finish_claim(void)
{
	zassert_ok(k_thread_join(&claim_thread, K_SECONDS(3)), "claim did not complete");
	return claim_ret;
}

/* Claim the user pipe, answering its setup script with @p ok_response */
static void claim_with_setup(bool ok_response)
{
	start_claim();
	expect_line(TEST_BACKEND_PIPE_USER3, MODEM_CELLULAR_TEST_DLCI_SETUP_CMD);
	if (ok_response) {
		ok(TEST_BACKEND_PIPE_USER3);
	} else {
		respond_error(TEST_BACKEND_PIPE_USER3);
	}
	zassert_ok(finish_claim());
	zassert_true(test_backend_pipe_is_open(TEST_BACKEND_PIPE_USER3));
}

/* Claim the user pipe, expecting it to be handed over without running the setup script */
static void claim_without_setup(void)
{
	zassert_ok(modem_at_user_pipe_claim(&chat, K_SECONDS(1)));
	expect_no_line(K_MSEC(100));
}

/* Initialisation run by SYS_INIT, which attaches to the user pipe pipelink */
int modem_at_user_pipe_init(void);

/* Reinitialise the driver, which also resets the pipelinks, then reattach the user pipe */
static void restart(void)
{
	modem_restart(modem);
	zassert_ok(modem_at_user_pipe_init());
}

static void flush_marker_handler(struct k_work *work)
{
	ARG_UNUSED(work);
}

/* Release the user pipe and wait for the release to complete */
static void release(void)
{
	static struct k_work marker;
	struct k_work_sync sync;

	modem_at_user_pipe_release();
	/* The release runs on the system workqueue, ahead of the marker */
	k_work_init(&marker, flush_marker_handler);
	zassert_equal(1, k_work_submit(&marker));
	(void)k_work_flush(&marker, &sync);
}

/* The user pipe cannot be claimed while the CMUX is down */
ZTEST(modem_cellular_at_user_pipe, test_not_connected)
{
	restart();
	advance_to(modem, BOOT_CMUX_PENDING);
	zassert_equal(-EPERM, modem_at_user_pipe_claim(&chat, K_NO_WAIT));
	zassert_false(test_backend_pipe_is_open(TEST_BACKEND_PIPE_USER3));
}

/* The first claim opens the pipe and runs the setup script, later claims reuse both */
ZTEST(modem_cellular_at_user_pipe, test_open_on_first_claim)
{
	restart();
	advance_to(modem, BOOT_AWAIT_APN);
	zassert_false(test_backend_pipe_is_open(TEST_BACKEND_PIPE_USER3),
		      "user pipe opened before the first claim");

	claim_with_setup(true);
	zassert_equal(-EBUSY, modem_at_user_pipe_claim(&chat, K_NO_WAIT));
	release();
	zassert_true(test_backend_pipe_is_open(TEST_BACKEND_PIPE_USER3),
		     "user pipe closed on release");

	claim_without_setup();
	release();
}

/* A failing setup script still hands over the pipe, and runs again on the next claim */
ZTEST(modem_cellular_at_user_pipe, test_setup_retried)
{
	restart();
	advance_to(modem, BOOT_AWAIT_APN);

	claim_with_setup(false);
	release();
	claim_with_setup(true);
	release();
	claim_without_setup();
	release();
}

/* An opening that outlasts the claim fails the claim. When it completes in the background,
 * the next claim uses the pipe as it is and runs the setup script that was never run on it.
 */
ZTEST(modem_cellular_at_user_pipe, test_setup_after_late_open)
{
	restart();
	advance_to(modem, BOOT_AWAIT_APN);
	test_backend_pipe_open_hold(TEST_BACKEND_PIPE_USER3, true);

	start_claim();
	zassert_equal(-EIO, finish_claim());
	zassert_false(test_backend_pipe_is_open(TEST_BACKEND_PIPE_USER3));

	test_backend_pipe_open_finish(TEST_BACKEND_PIPE_USER3);
	claim_with_setup(true);
	release();
	claim_without_setup();
	release();
}

/* The CMUX closing the pipe while it is claimed is not reported to the user pipe, the next
 * claim after the CMUX reconnects opens the pipe and runs the setup script again
 */
ZTEST(modem_cellular_at_user_pipe, test_reopened_after_disconnect)
{
	restart();
	advance_to(modem, BOOT_AWAIT_APN);
	claim_with_setup(true);

	suspend_and_shutdown(modem);
	zassert_false(test_backend_pipe_is_open(TEST_BACKEND_PIPE_USER3));
	release();
	zassert_equal(-EPERM, modem_at_user_pipe_claim(&chat, K_NO_WAIT));

	restart();
	advance_to(modem, BOOT_AWAIT_APN);
	zassert_false(test_backend_pipe_is_open(TEST_BACKEND_PIPE_USER3));
	claim_with_setup(true);
	release();
}

static void *at_user_pipe_setup(void)
{
	static const struct modem_chat_config config = {
		.receive_buf = chat_receive_buf,
		.receive_buf_size = sizeof(chat_receive_buf),
		.delimiter = (const uint8_t *)"\r",
		.delimiter_size = 1,
		.filter = (const uint8_t *)"\n",
		.filter_size = 1,
		.argv = chat_argv,
		.argv_size = ARRAY_SIZE(chat_argv),
	};

	zassert_ok(modem_chat_init(&chat, &config));
	return modem_test_setup();
}

static void at_user_pipe_after(void *fixture)
{
	/* A failed test can leave the claim blocked on a setup script that is never answered,
	 * or the pipe claimed
	 */
	if (claim_ret == -EINPROGRESS) {
		k_thread_abort(&claim_thread);
		claim_ret = 0;
	}
	release();
	modem_test_after(fixture);
}

ZTEST_SUITE(modem_cellular_at_user_pipe, NULL, at_user_pipe_setup, modem_test_before,
	    at_user_pipe_after, NULL);
