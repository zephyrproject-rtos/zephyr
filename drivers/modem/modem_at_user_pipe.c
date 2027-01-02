/*
 * Copyright (c) 2025 Embeint Holdings Pty Ltd
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/modem/at/user_pipe.h>
#include <zephyr/modem/pipelink.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>

#define AT_UTIL_MODEM_NODE    DT_ALIAS(modem)
#define AT_UTIL_PIPELINK_NAME _CONCAT(user_pipe_, CONFIG_MODEM_AT_USER_PIPE_IDX)

#define AT_UTIL_STATE_CONNECTED_BIT       0
#define AT_UTIL_STATE_PIPE_OPENED_BIT     1
#define AT_UTIL_STATE_PIPE_CLAIMED_BIT    2
#define AT_UTIL_STATE_PIPE_CONFIGURED_BIT 3

/* Generous upper bound on the channel opening, including retransmissions */
#define AT_UTIL_OPEN_TIMEOUT K_SECONDS(2)

MODEM_PIPELINK_DT_DECLARE(AT_UTIL_MODEM_NODE, AT_UTIL_PIPELINK_NAME);

static struct modem_pipelink *at_util_pipelink =
	MODEM_PIPELINK_DT_GET(AT_UTIL_MODEM_NODE, AT_UTIL_PIPELINK_NAME);

static struct k_sem at_util_pipe_access;
static struct k_work at_util_release_work;
static struct k_work at_util_drain_work;
static struct modem_chat *at_util_chat;
static atomic_t at_util_state;

LOG_MODULE_REGISTER(modem_at_user_pipe, CONFIG_MODEM_LOG_LEVEL);

static void at_util_pipe_drain(struct modem_pipe *pipe)
{
	uint8_t drain_buffer[16];
	int ret;

	do {
		ret = modem_pipe_receive(pipe, drain_buffer, sizeof(drain_buffer));
		if (ret > 0) {
			LOG_HEXDUMP_DBG(drain_buffer, ret, "discarded");
		}
	} while (ret > 0);
}

static void at_util_pipe_set_closed(void)
{
	atomic_and(&at_util_state,
		   ~(BIT(AT_UTIL_STATE_PIPE_OPENED_BIT) | BIT(AT_UTIL_STATE_PIPE_CONFIGURED_BIT)));
}

static void at_util_pipe_callback(struct modem_pipe *pipe, enum modem_pipe_event event,
				  void *user_data)
{
	ARG_UNUSED(user_data);

	switch (event) {
	case MODEM_PIPE_EVENT_OPENED:
		LOG_INF("pipe opened");
		atomic_set_bit(&at_util_state, AT_UTIL_STATE_PIPE_OPENED_BIT);
		break;

	case MODEM_PIPE_EVENT_RECEIVE_READY:
		/* Unsolicited data while the pipe is not claimed */
		k_work_submit(&at_util_drain_work);
		break;

	case MODEM_PIPE_EVENT_CLOSED:
		LOG_INF("pipe closed");
		at_util_pipe_set_closed();
		break;

	default:
		break;
	}
}

void at_util_pipelink_callback(struct modem_pipelink *link, enum modem_pipelink_event event,
			       void *user_data)
{
	ARG_UNUSED(user_data);

	switch (event) {
	case MODEM_PIPELINK_EVENT_CONNECTED:
		LOG_INF("pipe connected");
		/* The pipe is opened by the first claim */
		atomic_set_bit(&at_util_state, AT_UTIL_STATE_CONNECTED_BIT);
		break;

	case MODEM_PIPELINK_EVENT_DISCONNECTED:
		LOG_INF("pipe disconnected");
		/* Clear the connected state ASAP to prevent future claims.
		 * MODEM_PIPE_EVENT_CLOSED is not reported while the pipe is claimed,
		 * mark the pipe as closed so the next claim opens it again.
		 */
		atomic_clear_bit(&at_util_state, AT_UTIL_STATE_CONNECTED_BIT);
		at_util_pipe_set_closed();
		break;

	default:
		break;
	}
}

static void at_util_chat_detach(struct modem_pipe *pipe)
{
	__ASSERT_NO_MSG(at_util_chat != NULL);
	modem_chat_release(at_util_chat);
	at_util_chat = NULL;
	/* Releasing the chat also detaches the pipe, reattach to track it again */
	modem_pipe_attach(pipe, at_util_pipe_callback, NULL);
}

static void at_util_release_pipe_handler(struct k_work *work)
{
	struct modem_pipe *pipe = modem_pipelink_get_pipe(at_util_pipelink);

	ARG_UNUSED(work);

	if (atomic_test_and_clear_bit(&at_util_state, AT_UTIL_STATE_PIPE_CLAIMED_BIT)) {
		at_util_chat_detach(pipe);
		LOG_DBG("chat released");
		k_sem_give(&at_util_pipe_access);
	}
}

static void at_util_drain_handler(struct k_work *work)
{
	struct modem_pipe *pipe = modem_pipelink_get_pipe(at_util_pipelink);

	ARG_UNUSED(work);

	/* Pending data belongs to the current user if the pipe is claimed */
	if (k_sem_take(&at_util_pipe_access, K_NO_WAIT) < 0) {
		return;
	}

	at_util_pipe_drain(pipe);
	k_sem_give(&at_util_pipe_access);
}

static int at_util_pipe_open(struct modem_pipe *pipe)
{
	int rc;

	LOG_INF("opening pipe");

	modem_pipe_attach(pipe, at_util_pipe_callback, NULL);
	rc = modem_pipe_open(pipe, AT_UTIL_OPEN_TIMEOUT);
	if (rc < 0) {
		LOG_WRN("failed to open pipe (%d)", rc);
		/* Abort any opening still in progress */
		(void)modem_pipe_close_async(pipe);
		return rc;
	}

	atomic_set_bit(&at_util_state, AT_UTIL_STATE_PIPE_OPENED_BIT);
	return 0;
}

static void at_util_pipe_setup(struct modem_chat *chat)
{
	const struct modem_chat_script *script = modem_pipelink_get_setup_script(at_util_pipelink);
	int rc;

	if (script == NULL) {
		return;
	}

	rc = modem_chat_run_script(chat, script);
	if (rc < 0) {
		/* The pipe remains usable without the setup applied, retry on the next claim */
		LOG_WRN("setup script failed (%d)", rc);
		return;
	}

	atomic_set_bit(&at_util_state, AT_UTIL_STATE_PIPE_CONFIGURED_BIT);
}

int modem_at_user_pipe_claim(struct modem_chat *chat, k_timeout_t timeout)
{
	struct modem_pipe *pipe = modem_pipelink_get_pipe(at_util_pipelink);
	int rc;

	if (!atomic_test_bit(&at_util_state, AT_UTIL_STATE_CONNECTED_BIT)) {
		/* No expectation the pipe will become available in any reasonable timeframe */
		return -EPERM;
	}

	/* Wait until the pipe is available */
	if (k_sem_take(&at_util_pipe_access, timeout) < 0) {
		return -EBUSY;
	}

	if (!atomic_test_bit(&at_util_state, AT_UTIL_STATE_CONNECTED_BIT)) {
		/* Pipe is available but underlying channel disconnected while waiting */
		k_sem_give(&at_util_pipe_access);
		return -EPERM;
	}

	if (!atomic_test_bit(&at_util_state, AT_UTIL_STATE_PIPE_OPENED_BIT)) {
		rc = at_util_pipe_open(pipe);
		if (rc < 0) {
			k_sem_give(&at_util_pipe_access);
			return -EIO;
		}
	}

	/* Drain any pending bytes that the modem queued before the pipe was opened,
	 * or that the previous user may not have consumed.
	 */
	at_util_pipe_drain(pipe);

	__ASSERT_NO_MSG(at_util_chat == NULL);
	at_util_chat = chat;
	rc = modem_chat_attach(at_util_chat, pipe);
	__ASSERT_NO_MSG(rc == 0);

	/* Pipe events go to the chat once attached, catch the pipe closing before that */
	if (!atomic_test_bit(&at_util_state, AT_UTIL_STATE_CONNECTED_BIT)) {
		/* Opening may have marked the pipe opened after the disconnect cleared it */
		at_util_pipe_set_closed();
	}
	if (!atomic_test_bit(&at_util_state, AT_UTIL_STATE_PIPE_OPENED_BIT)) {
		at_util_chat_detach(pipe);
		k_sem_give(&at_util_pipe_access);
		return -EIO;
	}

	atomic_set_bit(&at_util_state, AT_UTIL_STATE_PIPE_CLAIMED_BIT);

	if (!atomic_test_bit(&at_util_state, AT_UTIL_STATE_PIPE_CONFIGURED_BIT)) {
		/* Channel configuration may not persist across the pipe closing */
		at_util_pipe_setup(chat);
	}

	LOG_DBG("chat attached");
	return 0;
}

void modem_at_user_pipe_release(void)
{
	k_work_submit(&at_util_release_work);
}

int modem_at_user_pipe_init(void)
{
	/* Initialise workers and setup callbacks */
	k_sem_init(&at_util_pipe_access, 1, 1);
	k_work_init(&at_util_release_work, at_util_release_pipe_handler);
	k_work_init(&at_util_drain_work, at_util_drain_handler);
	modem_pipelink_attach(at_util_pipelink, at_util_pipelink_callback, NULL);
	return 0;
}

SYS_INIT(modem_at_user_pipe_init, APPLICATION, 0);
