/*
 * Copyright (c) 2022 Trackunit Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*************************************************************************************************/
/*                                        Dependencies                                           */
/*************************************************************************************************/
#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <string.h>

#include <zephyr/modem/chat.h>
#include <modem_backend_mock.h>

/*************************************************************************************************/
/*                                         Instances                                             */
/*************************************************************************************************/
static struct modem_chat cmd;
static uint8_t cmd_delimiter[] = {'\r', '\n'};
static uint8_t cmd_receive_buf[128];
static uint8_t *cmd_argv[32];
static uint32_t cmd_user_data = 0x145212;

static struct modem_backend_mock mock;
static uint8_t mock_rx_buf[128];
static uint8_t mock_tx_buf[128];
static struct modem_pipe *mock_pipe;

/*************************************************************************************************/
/*                                        Track callbacks                                        */
/*************************************************************************************************/
#define MODEM_CHAT_UTEST_ON_IMEI_CALLED_BIT		 (0)
#define MODEM_CHAT_UTEST_ON_CREG_CALLED_BIT		 (1)
#define MODEM_CHAT_UTEST_ON_CGREG_CALLED_BIT		 (2)
#define MODEM_CHAT_UTEST_ON_QENG_SERVINGCELL_CALLED_BIT	 (3)
#define MODEM_CHAT_UTEST_ON_NO_CARRIER_CALLED_BIT	 (4)
#define MODEM_CHAT_UTEST_ON_ERROR_CALLED_BIT		 (5)
#define MODEM_CHAT_UTEST_ON_RDY_CALLED_BIT		 (6)
#define MODEM_CHAT_UTEST_ON_APP_RDY_CALLED_BIT		 (7)
#define MODEM_CHAT_UTEST_ON_NORMAL_POWER_DOWN_CALLED_BIT (8)
#define MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT		 (9)
#define MODEM_CHAT_UTEST_ON_CMGL_PARTIAL_CALLED_BIT	 (10)
#define MODEM_CHAT_UTEST_ON_CMGL_PARTIAL_ANY_CALLED_BIT	 (11)
#define MODEM_CHAT_UTEST_ON_RESTART_SCRIPT_CALLBACK_BIT	 (12)

static atomic_t callback_called;
static atomic_t pipe_events;
static struct modem_pipe *observed_pipe;
static void *observed_user_data;

/* Called with the pipe spinlock held, so record values and assert in the test */
static void on_pipe_event(struct modem_pipe *pipe, enum modem_pipe_event event, void *user_data)
{
	observed_pipe = pipe;
	observed_user_data = user_data;
	atomic_set_bit(&pipe_events, event);
}

/*************************************************************************************************/
/*                                  Script callbacks args copy                                   */
/*************************************************************************************************/
static uint8_t argv_buffers[32][128];
static uint16_t argc_buffers;

static void clone_args(char **argv, uint16_t argc)
{
	argc_buffers = argc;

	for (uint16_t i = 0; i < argc; i++) {
		memcpy(argv_buffers[i], argv[i], strlen(argv[i]) + 1);
	}
}

/*************************************************************************************************/
/*                                   Script match callbacks                                      */
/*************************************************************************************************/
static void on_imei(struct modem_chat *cmd, char **argv, uint16_t argc, void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_IMEI_CALLED_BIT);
	clone_args(argv, argc);
}

static void on_creg(struct modem_chat *cmd, char **argv, uint16_t argc, void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_CREG_CALLED_BIT);
	clone_args(argv, argc);
}

static void on_cgreg(struct modem_chat *cmd, char **argv, uint16_t argc, void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_CGREG_CALLED_BIT);
	clone_args(argv, argc);
}

static void on_qeng_serving_cell(struct modem_chat *cmd, char **argv, uint16_t argc,
				 void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_QENG_SERVINGCELL_CALLED_BIT);
	clone_args(argv, argc);
}

static void on_no_carrier(struct modem_chat *cmd, char **argv, uint16_t argc, void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_NO_CARRIER_CALLED_BIT);
	clone_args(argv, argc);
}

static void on_error(struct modem_chat *cmd, char **argv, uint16_t argc, void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_ERROR_CALLED_BIT);
	clone_args(argv, argc);
}

static void *rdy_user_data;

static void on_rdy(struct modem_chat *cmd, char **argv, uint16_t argc, void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_RDY_CALLED_BIT);
	rdy_user_data = user_data;
	clone_args(argv, argc);
}

static void on_app_rdy(struct modem_chat *cmd, char **argv, uint16_t argc, void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_APP_RDY_CALLED_BIT);
	clone_args(argv, argc);
}

static void on_normal_power_down(struct modem_chat *cmd, char **argv, uint16_t argc,
				 void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_NORMAL_POWER_DOWN_CALLED_BIT);
	clone_args(argv, argc);
}

static void on_cmgl_partial(struct modem_chat *cmd, char **argv, uint16_t argc, void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_CMGL_PARTIAL_CALLED_BIT);
	clone_args(argv, argc);
}

static void on_cmgl_any_partial(struct modem_chat *cmd, char **argv, uint16_t argc,
				void *user_data)
{
	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_CMGL_PARTIAL_ANY_CALLED_BIT);
	clone_args(argv, argc);
}

/*************************************************************************************************/
/*                                       Script callback                                         */
/*************************************************************************************************/
static enum modem_chat_script_result script_result;
static void *script_result_user_data;
static const struct modem_chat_script_chat *script_result_script_chat;
static enum modem_chat_script_result restart_script_result;
static int restart_script_run_ret;

static void on_script_result(struct modem_chat *chat, enum modem_chat_script_result result,
			     const struct modem_chat_script_completion_info *info, void *user_data)
{
	zassert_not_null(chat);
	zassert_not_null(info);
	zassert_not_null(info->script);
	zassert_not_null(info->script_chat);

	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT);
	script_result = result;
	script_result_user_data = user_data;
	script_result_script_chat = info->script_chat;
}

static void on_restart_script_result(struct modem_chat *chat, enum modem_chat_script_result result,
				     const struct modem_chat_script_completion_info *info,
				     void *user_data);
static void on_restart_script_start_next(struct modem_chat *chat,
					 enum modem_chat_script_result result,
					 const struct modem_chat_script_completion_info *info,
					 void *user_data);

/*************************************************************************************************/
/*                                            Script                                             */
/*************************************************************************************************/
MODEM_CHAT_MATCH_DEFINE(ok_match, "OK", "", NULL);
MODEM_CHAT_MATCH_DEFINE(imei_match, "", "", on_imei);
MODEM_CHAT_MATCH_DEFINE(creg_match, "CREG: ", ",", on_creg);
MODEM_CHAT_MATCH_DEFINE(cgreg_match, "CGREG: ", ",", on_cgreg);
MODEM_CHAT_MATCH_DEFINE(qeng_servinc_cell_match, "+QENG: \"servingcell\",", ",",
			on_qeng_serving_cell);

MODEM_CHAT_MATCHES_DEFINE(unsol_matches, MODEM_CHAT_MATCH("RDY", "", on_rdy),
			  MODEM_CHAT_MATCH("APP RDY", "", on_app_rdy),
			  MODEM_CHAT_MATCH("NORMAL POWER DOWN", "", on_normal_power_down));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(
	script_cmds, MODEM_CHAT_SCRIPT_CMD_RESP("AT", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("ATE0", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("IMEI?", imei_match), MODEM_CHAT_SCRIPT_CMD_RESP("", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CREG?;+CGREG?", creg_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("", cgreg_match), MODEM_CHAT_SCRIPT_CMD_RESP("", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+QENG=\"servingcell\"", qeng_servinc_cell_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("", ok_match));

MODEM_CHAT_MATCHES_DEFINE(abort_matches, MODEM_CHAT_MATCH("NO CARRIER", "", on_no_carrier),
			  MODEM_CHAT_MATCH("ERROR ", ",:", on_error));

MODEM_CHAT_SCRIPT_DEFINE(script, script_cmds, abort_matches, on_script_result, 4);

/*************************************************************************************************/
/*                             Script implementing partial matches                               */
/*************************************************************************************************/
MODEM_CHAT_MATCHES_DEFINE(
	cmgl_matches,
	MODEM_CHAT_MATCH_INITIALIZER("+CMGL: ", ",", on_cmgl_partial, false, true),
	MODEM_CHAT_MATCH_INITIALIZER("", "", on_cmgl_any_partial, false, true),
	MODEM_CHAT_MATCH_INITIALIZER("OK", "", NULL, false, false)
);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(
	script_partial_cmds,
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CMGL=4", cmgl_matches),
);

MODEM_CHAT_SCRIPT_DEFINE(script_partial, script_partial_cmds, abort_matches, on_script_result, 4);

/*************************************************************************************************/
/*                         Script containing timeout script chat command                         */
/*************************************************************************************************/
MODEM_CHAT_SCRIPT_CMDS_DEFINE(
	script_timeout_cmd_cmds,
	MODEM_CHAT_SCRIPT_CMD_RESP("AT", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_NONE("", 4000),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT", ok_match),
);

MODEM_CHAT_SCRIPT_DEFINE(script_timeout_cmd, script_timeout_cmd_cmds, abort_matches,
			 on_script_result, 10);

/*************************************************************************************************/
/*                           Small echo script and mock transactions                             */
/*************************************************************************************************/
static const uint8_t at_echo_data[] = {'A', 'T', '\r', '\n'};
static const struct modem_backend_mock_transaction at_echo_transaction = {
	.get = at_echo_data,
	.get_size = sizeof(at_echo_data),
	.put = at_echo_data,
	.put_size = sizeof(at_echo_data),
};

static const uint8_t at_echo_error_data[] = {'E', 'R', 'R', 'O', 'R', ' ', '1', '\r', '\n'};
static const struct modem_backend_mock_transaction at_echo_error_transaction = {
	.get = at_echo_data,
	.get_size = sizeof(at_echo_data),
	.put = at_echo_error_data,
	.put_size = sizeof(at_echo_error_data),
};

MODEM_CHAT_MATCH_DEFINE(at_match, "AT", "", NULL);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(
	script_echo_cmds,
	MODEM_CHAT_SCRIPT_CMD_RESP("AT", at_match),
);

MODEM_CHAT_SCRIPT_DEFINE(script_echo, script_echo_cmds, abort_matches, on_script_result, 4);

/*************************************************************************************************/
/*                Scripts for starting a script from a script completion callback                 */
/*************************************************************************************************/
MODEM_CHAT_MATCH_DEFINE(first_match, "FIRST", "", NULL);
MODEM_CHAT_MATCH_DEFINE(second_match, "SECOND", "", NULL);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(
	script_callback_restart_first_cmds,
	MODEM_CHAT_SCRIPT_CMD_RESP("FIRST", first_match),
);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(
	script_callback_restart_second_cmds,
	MODEM_CHAT_SCRIPT_CMD_RESP("SECOND", second_match),
);

MODEM_CHAT_SCRIPT_DEFINE(script_callback_restart_first, script_callback_restart_first_cmds,
			 abort_matches, on_restart_script_start_next, 4);
MODEM_CHAT_SCRIPT_DEFINE(script_callback_restart_second, script_callback_restart_second_cmds,
			 abort_matches, on_restart_script_result, 4);

static void on_restart_script_start_next(struct modem_chat *chat,
					 enum modem_chat_script_result result,
					 const struct modem_chat_script_completion_info *info,
					 void *user_data)
{
	zassert_equal(chat, &cmd);
	zassert_not_null(info);
	zassert_equal(info->script, &script_callback_restart_first);
	zassert_equal(info->script_chat, &script_callback_restart_first_cmds[0]);
	zassert_equal(result, MODEM_CHAT_SCRIPT_RESULT_SUCCESS);
	zassert_equal(user_data, &cmd_user_data);

	restart_script_run_ret = modem_chat_script_run(chat, &script_callback_restart_second);
}

static void on_restart_script_result(struct modem_chat *chat, enum modem_chat_script_result result,
				     const struct modem_chat_script_completion_info *info,
				     void *user_data)
{
	zassert_equal(chat, &cmd);
	zassert_not_null(info);
	zassert_equal(info->script, &script_callback_restart_second);
	zassert_equal(info->script_chat, &script_callback_restart_second_cmds[0]);
	zassert_equal(user_data, &cmd_user_data);

	atomic_set_bit(&callback_called, MODEM_CHAT_UTEST_ON_RESTART_SCRIPT_CALLBACK_BIT);
	restart_script_result = result;
}

/*************************************************************************************************/
/*                                      Script responses                                         */
/*************************************************************************************************/
static const char at_response[] = "AT\r\n";
static const char ok_response[] = "OK\r\n";
static const char imei_response[] = "23412354123123\r\n";
static const char creg_response[] = "CREG: 1,2\r\n";
static const char cgreg_response[] = "CGREG: 10,43\r\n";

static const char qeng_servinc_cell_response[] = "+QENG: \"servingcell\",\"NOCONN\",\"GSM\",260"
						 ",03,E182,AEAD,52,32,2,-68,255,255,0,38,38,1,,"
						 ",,,,,,,,\r\n";

static const char cmgl_response_0[] = "+CMGL: 1,1,,50\r\n";
static const char cmgl_response_1[] = "07911326060032F064A9542954\r\n";

/*************************************************************************************************/
/*                              Script overriding the user data                                  */
/*************************************************************************************************/
static uint32_t script_user_data = 0x7341;
static void *match_user_data;

static void on_user_data_match(struct modem_chat *chat, char **argv, uint16_t argc, void *user_data)
{
	match_user_data = user_data;
}

MODEM_CHAT_MATCH_DEFINE(user_data_ok_match, "OK", "", on_user_data_match);
MODEM_CHAT_MATCHES_DEFINE(user_data_abort_matches,
			  MODEM_CHAT_MATCH("ERROR", "", on_user_data_match));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(script_user_data_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT", user_data_ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT", user_data_ok_match));

static const struct modem_chat_script script_user_data_override = {
	.name = "script_user_data_override",
	.script_chats = script_user_data_cmds,
	.script_chats_size = ARRAY_SIZE(script_user_data_cmds),
	.abort_matches = user_data_abort_matches,
	.abort_matches_size = ARRAY_SIZE(user_data_abort_matches),
	.callback = on_script_result,
	.timeout = 4,
	.user_data = &script_user_data,
};

/*************************************************************************************************/
/*                                         Test setup                                            */
/*************************************************************************************************/
static void *test_modem_chat_setup(void)
{
	const struct modem_chat_config cmd_config = {
		.user_data = &cmd_user_data,
		.pipe_callback = on_pipe_event,
		.receive_buf = cmd_receive_buf,
		.receive_buf_size = ARRAY_SIZE(cmd_receive_buf),
		.delimiter = cmd_delimiter,
		.delimiter_size = ARRAY_SIZE(cmd_delimiter),
		.filter = NULL,
		.filter_size = 0,
		.argv = cmd_argv,
		.argv_size = ARRAY_SIZE(cmd_argv),
		.unsol_matches = unsol_matches,
		.unsol_matches_size = ARRAY_SIZE(unsol_matches),
	};

	zassert(modem_chat_init(&cmd, &cmd_config) == 0, "Failed to init modem CMD");

	const struct modem_backend_mock_config mock_config = {
		.rx_buf = mock_rx_buf,
		.rx_buf_size = ARRAY_SIZE(mock_rx_buf),
		.tx_buf = mock_tx_buf,
		.tx_buf_size = ARRAY_SIZE(mock_tx_buf),
		.limit = CONFIG_MODEM_MOCK_BACKEND_LIMIT,
	};

	mock_pipe = modem_backend_mock_init(&mock, &mock_config);
	zassert(modem_pipe_open(mock_pipe, K_SECONDS(10)) == 0, "Failed to open mock pipe");
	zassert(modem_chat_attach(&cmd, mock_pipe) == 0, "Failed to attach pipe mock to modem CMD");
	return NULL;
}

static void test_modem_chat_before(void *f)
{
	/* Reset callback called */
	atomic_set(&callback_called, 0);
	atomic_set(&pipe_events, 0);
	observed_pipe = NULL;
	observed_user_data = NULL;
	script_result_script_chat = NULL;
	script_result_user_data = NULL;
	match_user_data = NULL;
	rdy_user_data = NULL;
	restart_script_result = MODEM_CHAT_SCRIPT_RESULT_TIMEOUT;
	restart_script_run_ret = -EALREADY;

	/* Reset mock pipe */
	modem_backend_mock_reset(&mock);
}

static void test_modem_chat_after(void *f)
{
	/* Abort script */
	modem_chat_script_abort(&cmd);

	k_msleep(100);
}

/*************************************************************************************************/
/*                                          Buffers                                              */
/*************************************************************************************************/
static uint8_t buffer[4096];

/*************************************************************************************************/
/*                                           Tests                                               */
/*************************************************************************************************/
ZTEST(modem_chat, test_pipe_events_observed)
{
	modem_pipe_notify_receive_ready(mock_pipe);
	modem_pipe_notify_transmit_idle(mock_pipe);
	modem_pipe_notify_closed(mock_pipe);
	/* Restore the shared fixture to the open state expected by later tests. */
	modem_pipe_notify_opened(mock_pipe);

	for (int event = MODEM_PIPE_EVENT_OPENED; event <= MODEM_PIPE_EVENT_CLOSED; event++) {
		zassert_true(atomic_test_bit(&pipe_events, event), "pipe event %d not observed",
			     event);
	}
	zassert_equal(observed_pipe, mock_pipe);
	zassert_equal(observed_user_data, &cmd_user_data);
}

ZTEST(modem_chat, test_script_no_error)
{
	bool called;

	zassert_true(modem_chat_script_run(&cmd, &script) == 0, "Failed to start script");
	k_msleep(100);

	/*
	 * Script sends "AT\r\n"
	 * Modem responds "AT\r\n"
	 * Modem responds "OK\r\n"
	 */

	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "AT\r", sizeof("AT\r") - 1) == 0,
		     "Request not sent as expected");

	modem_backend_mock_put(&mock, at_response, sizeof(at_response) - 1);
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);

	k_msleep(100);

	/*
	 * Script sends "ATE0\r\n"
	 * Modem responds "OK\r\n"
	 */

	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "ATE0\r\n", sizeof("ATE0\r\n") - 1) == 0,
		     "Request not sent as expected");

	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);

	k_msleep(100);

	/*
	 * Script sends "IMEI?\r\n"
	 * Modem responds "23412354123123\r\n"
	 * Modem responds "OK\r\n"
	 */

	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "IMEI?\r\n", sizeof("IMEI?\r\n") - 1) == 0,
		     "Request not sent as expected");

	modem_backend_mock_put(&mock, imei_response, sizeof(imei_response) - 1);
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);

	k_msleep(100);

	zassert_true(atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_IMEI_CALLED_BIT) == true,
		     "Expected IMEI callback called");

	zassert_true(argv_buffers[0][0] == '\0', "Unexpected argv");
	zassert_true(memcmp(argv_buffers[1], "23412354123123", sizeof("23412354123123")) == 0,
		     "Unexpected argv");

	zassert_true(argc_buffers == 2, "Unexpected argc");

	/*
	 * Script sends "AT+CREG?;+CGREG?\r\n"
	 * Modem responds "CREG: 1,2\r\n"
	 * Modem responds "CGREG: 1,2\r\n"
	 * Modem responds "OK\r\n"
	 */

	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "AT+CREG?;+CGREG?\r\n", sizeof("AT+CREG?;+CGREG?\r\n") - 1) ==
			     0,
		     "Request not sent as expected");

	modem_backend_mock_put(&mock, creg_response, sizeof(creg_response) - 1);

	k_msleep(100);

	zassert_true(memcmp(argv_buffers[0], "CREG: ", sizeof("CREG: ")) == 0, "Unexpected argv");
	zassert_true(memcmp(argv_buffers[1], "1", sizeof("1")) == 0, "Unexpected argv");
	zassert_true(memcmp(argv_buffers[2], "2", sizeof("2")) == 0, "Unexpected argv");
	zassert_true(argc_buffers == 3, "Unexpected argc");
	modem_backend_mock_put(&mock, cgreg_response, sizeof(cgreg_response) - 1);

	k_msleep(100);

	zassert_true(memcmp(argv_buffers[0], "CGREG: ", sizeof("CGREG: ")) == 0, "Unexpected argv");
	zassert_true(memcmp(argv_buffers[1], "10", sizeof("10")) == 0, "Unexpected argv");
	zassert_true(memcmp(argv_buffers[2], "43", sizeof("43")) == 0, "Unexpected argv");
	zassert_true(argc_buffers == 3, "Unexpected argc");
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);

	k_msleep(100);

	/*
	 * Script sends "AT+QENG=\"servingcell\"\r\n"
	 * Modem responds qeng_servinc_cell_response (long string)
	 * Modem responds "OK\r\n"
	 */

	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "AT+QENG=\"servingcell\"\r\n",
			    sizeof("AT+QENG=\"servingcell\"\r\n") - 1) == 0,
		     "Request not sent as expected");

	modem_backend_mock_put(&mock, qeng_servinc_cell_response,
			       sizeof(qeng_servinc_cell_response) - 1);

	k_msleep(100);

	zassert_true(memcmp(argv_buffers[0], "+QENG: \"servingcell\",",
			    sizeof("+QENG: \"servingcell\",")) == 0,
		     "Unexpected argv");

	zassert_true(memcmp(argv_buffers[1], "\"NOCONN\"", sizeof("\"NOCONN\"")) == 0,
		     "Unexpected argv");

	zassert_true(memcmp(argv_buffers[10], "-68", sizeof("-68")) == 0, "Unexpected argv");
	zassert_true(argv_buffers[25][0] == '\0', "Unexpected argv");
	zassert_true(argc_buffers == 26, "Unexpected argc");

	/*
	 * Script ends after modem responds OK
	 */

	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT);
	zassert_true(called == false, "Script callback should not have been called yet");
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);

	k_msleep(100);

	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT);
	zassert_true(called == true, "Script callback should have been called");
	zassert_true(script_result == MODEM_CHAT_SCRIPT_RESULT_SUCCESS,
		     "Script result should be SUCCESS");
	zassert_true(script_result_user_data == &cmd_user_data,
		     "Script result callback user data is incorrect");
	zassert_equal(script_result_script_chat, &script_cmds[ARRAY_SIZE(script_cmds) - 1],
		      "Script result callback script chat is incorrect");
}

ZTEST(modem_chat, test_start_script_twice_then_abort)
{
	bool called;

	zassert_true(modem_chat_script_run(&cmd, &script) == 0, "Failed to start script");

	k_msleep(100);

	zassert_true(modem_chat_script_run(&cmd, &script) == -EBUSY,
		     "Started new script while script is running");

	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT);
	zassert_true(called == false, "Script callback should not have been called yet");
	modem_chat_script_abort(&cmd);

	k_msleep(100);

	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT);
	zassert_true(called == true, "Script callback should have been called");
	zassert_true(script_result == MODEM_CHAT_SCRIPT_RESULT_ABORT,
		     "Script result should be ABORT");
	zassert_true(script_result_user_data == &cmd_user_data,
		     "Script result callback user data is incorrect");
	zassert_equal(script_result_script_chat, &script_cmds[0],
		      "Script result callback script chat is incorrect");
}

ZTEST(modem_chat, test_script_abort_on_second_chat)
{
	int ret;
	bool called;

	zassert_ok(modem_chat_script_run(&cmd, &script), "Failed to start script");
	k_msleep(100);

	ret = modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_equal(ret, sizeof("AT\r\n") - 1);
	zassert_mem_equal(buffer, "AT\r\n", sizeof("AT\r\n") - 1,
			  "First request not sent as expected");

	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);

	ret = modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_equal(ret, sizeof("ATE0\r\n") - 1);
	zassert_mem_equal(buffer, "ATE0\r\n", sizeof("ATE0\r\n") - 1,
			  "Second request not sent as expected");

	modem_backend_mock_put(&mock, "ERROR 1\r\n", sizeof("ERROR 1\r\n") - 1);
	k_msleep(100);

	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT);
	zassert_true(called, "Script callback should have been called");
	zassert_equal(script_result, MODEM_CHAT_SCRIPT_RESULT_ABORT,
		      "Script result should be ABORT");
	zassert_equal(script_result_script_chat, &script_cmds[1],
		      "Script result callback script chat is incorrect");
	zassert_false(modem_chat_is_running(&cmd));
}

ZTEST(modem_chat, test_start_script_from_completion_callback)
{
	int ret;
	bool called;

	zassert_ok(modem_chat_script_run(&cmd, &script_callback_restart_first),
		   "Failed to start first script");
	k_msleep(100);

	ret = modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_equal(ret, sizeof("FIRST\r\n") - 1);
	zassert_mem_equal(buffer, "FIRST\r\n", sizeof("FIRST\r\n") - 1,
			  "First request not sent as expected");

	modem_backend_mock_put(&mock, "FIRST\r\n", sizeof("FIRST\r\n") - 1);
	k_msleep(100);

	zassert_ok(restart_script_run_ret, "Failed to start second script from callback");
	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_RESTART_SCRIPT_CALLBACK_BIT);
	zassert_false(called, "Second script callback should not have been called yet");

	ret = modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_equal(ret, sizeof("SECOND\r\n") - 1);
	zassert_mem_equal(buffer, "SECOND\r\n", sizeof("SECOND\r\n") - 1,
			  "Second request not sent as expected");

	modem_backend_mock_put(&mock, "SECOND\r\n", sizeof("SECOND\r\n") - 1);
	k_msleep(100);

	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_RESTART_SCRIPT_CALLBACK_BIT);
	zassert_true(called, "Second script callback should have been called");
	zassert_equal(restart_script_result, MODEM_CHAT_SCRIPT_RESULT_SUCCESS,
		      "Second script should have stopped with success");
	zassert_false(modem_chat_is_running(&cmd));
	zassert_equal(modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer)), 0,
		      "Script sent too many requests");
}

ZTEST(modem_chat, test_start_script_then_time_out)
{
	bool called;

	zassert_true(modem_chat_script_run(&cmd, &script) == 0, "Failed to start script");
	k_msleep(100);

	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT);
	zassert_true(called == false, "Script callback should not have been called yet");

	k_msleep(5900);

	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT);
	zassert_true(called == true, "Script callback should have been called");
	zassert_true(script_result == MODEM_CHAT_SCRIPT_RESULT_TIMEOUT,
		     "Script result should be TIMEOUT");
	zassert_true(script_result_user_data == &cmd_user_data,
		     "Script result callback user data is incorrect");
	zassert_equal(script_result_script_chat, &script_cmds[0],
		      "Script result callback script chat is incorrect");
}

ZTEST(modem_chat, test_release_cancels_work_items)
{
	struct k_work_sync sync;

	zassert_ok(modem_chat_run_script_async(&cmd, &script_timeout_cmd),
		   "Failed to start script");
	k_msleep(100);
	zassert_equal(modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer)),
		      sizeof("AT\r\n") - 1, "Request not sent as expected");

	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);
	zassert_true(k_work_delayable_is_pending(&cmd.script_timeout_work),
		     "Script timeout work was not scheduled");
	zassert_true(k_work_delayable_is_pending(&cmd.script_send_timeout_work),
		     "Script send timeout work was not scheduled");

	modem_chat_release(&cmd);

	zexpect_equal(k_work_busy_get(&cmd.script_run_work), 0,
		      "Script run work was not cancelled");
	zexpect_equal(k_work_delayable_busy_get(&cmd.script_timeout_work), 0,
		      "Script timeout work was not cancelled");
	zexpect_equal(k_work_busy_get(&cmd.script_abort_work), 0,
		      "Script abort work was not cancelled");
	zexpect_equal(k_work_busy_get(&cmd.script_send_work), 0,
		      "Script send work was not cancelled");
	zexpect_equal(k_work_delayable_busy_get(&cmd.script_send_timeout_work), 0,
		      "Script send timeout work was not cancelled");
	zexpect_equal(k_work_busy_get(&cmd.receive_work), 0,
		      "Receive work was not cancelled");

	/* Keep the test suite safe when either expectation fails. */
	k_work_cancel_delayable_sync(&cmd.script_timeout_work, &sync);
	k_work_cancel_delayable_sync(&cmd.script_send_timeout_work, &sync);
	zassert_ok(modem_chat_attach(&cmd, mock_pipe), "Failed to reattach modem chat");
}

ZTEST(modem_chat, test_script_with_partial_matches)
{
	bool called;

	zassert_true(modem_chat_script_run(&cmd, &script_partial) == 0, "Failed to start script");
	k_msleep(100);

	/*
	 * Script sends "AT+CMGL=4\r";
	 */

	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "AT+CMGL=4\r", sizeof("AT+CMGL=4\r") - 1) == 0,
		     "Request not sent as expected");

	/*
	 * Modem will return the following sequence 3 times
	 * "+CMGL: 1,1,,50\r";
	 * "07911326060032F064A9542954\r"
	 */

	for (uint8_t i = 0; i < 3; i++) {
		atomic_set(&callback_called, 0);
		modem_backend_mock_put(&mock, cmgl_response_0, sizeof(cmgl_response_0) - 1);
		k_msleep(100);

		called = atomic_test_bit(&callback_called,
					 MODEM_CHAT_UTEST_ON_CMGL_PARTIAL_CALLED_BIT);
		zassert_equal(called, true, "Match callback not called");
		zassert_equal(argc_buffers, 5, "Incorrect number of args");
		zassert_str_equal(argv_buffers[0], "+CMGL: ",
				  "Incorrect argv received");
		zassert_str_equal(argv_buffers[1], "1",
				  "Incorrect argv received");
		zassert_str_equal(argv_buffers[2], "1",
				  "Incorrect argv received");
		zassert_str_equal(argv_buffers[3], "",
				  "Incorrect argv received");
		zassert_str_equal(argv_buffers[4], "50",
				  "Incorrect argv received");

		atomic_set(&callback_called, 0);
		modem_backend_mock_put(&mock, cmgl_response_1, sizeof(cmgl_response_1) - 1);
		k_msleep(100);

		called = atomic_test_bit(&callback_called,
					 MODEM_CHAT_UTEST_ON_CMGL_PARTIAL_ANY_CALLED_BIT);
		zassert_equal(called, true, "Match callback not called");
		zassert_equal(argc_buffers, 2, "Incorrect number of args");
		zassert_str_equal(argv_buffers[0], "",
				  "Incorrect argv received");
		zassert_str_equal(argv_buffers[1],
				  "07911326060032F064A9542954",
				  "Incorrect argv received");
	}

	atomic_set(&callback_called, 0);
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);

	/*
	 * Modem returns "OK\r"
	 * Script terminates
	 */

	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT);
	zassert_true(called == true, "Script callback should have been called");
	zassert_equal(script_result, MODEM_CHAT_SCRIPT_RESULT_SUCCESS,
		      "Script should have stopped with success");
	zassert_equal(script_result_script_chat, &script_partial_cmds[0],
		      "Script result callback script chat is incorrect");

	/* Assert no data was sent except the request */
	zassert_equal(modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer)), 0,
		      "Script sent too many requests");
}

ZTEST(modem_chat, test_script_run_sync_complete)
{
	modem_backend_mock_prime(&mock, &at_echo_transaction);
	zassert_ok(modem_chat_run_script(&cmd, &script_echo), "Failed to run echo script");
	zassert_equal(script_result_script_chat, &script_echo_cmds[0],
		      "Script result callback script chat is incorrect");
}

ZTEST(modem_chat, test_script_run_sync_timeout)
{
	zassert_equal(modem_chat_run_script(&cmd, &script_echo), -EAGAIN,
		      "Failed to run echo script");
	zassert_equal(script_result_script_chat, &script_echo_cmds[0],
		      "Script result callback script chat is incorrect");
}

ZTEST(modem_chat, test_script_run_sync_abort)
{
	modem_backend_mock_prime(&mock, &at_echo_error_transaction);
	zassert_equal(modem_chat_run_script(&cmd, &script_echo), -EAGAIN,
		      "Echo script should time out and return -EAGAIN");
	zassert_equal(script_result_script_chat, &script_echo_cmds[0],
		      "Script result callback script chat is incorrect");
}

ZTEST(modem_chat, test_script_run_dynamic_script_sync)
{
	char match[] = "AT";
	char separators[] = ",";
	char request[] = "AT";
	char name[] = "Dynamic";

	struct modem_chat_match stack_response_match = {
		.match = NULL,
		.match_size = 0,
		.separators = NULL,
		.separators_size = 0,
		.wildcards = false,
		.partial = false,
		.callback = NULL,
	};

	struct modem_chat_script_chat stack_script_chat = {
		.request = NULL,
		.response_matches = &stack_response_match,
		.response_matches_size = 1,
		.timeout = 0,
	};

	struct modem_chat_script stack_script = {
		.name = name,
		.script_chats = &stack_script_chat,
		.script_chats_size = 1,
		.abort_matches = NULL,
		.abort_matches_size = 0,
		.callback = NULL,
		.timeout = 1,
	};

	stack_response_match.match = match;
	stack_response_match.match_size = strlen(match);
	stack_response_match.separators = separators;
	stack_response_match.separators_size = strlen(match);
	stack_script_chat.request = request;
	stack_script_chat.request_size = strlen(request);

	modem_backend_mock_prime(&mock, &at_echo_transaction);
	zassert_ok(modem_chat_run_script(&cmd, &stack_script), "Failed to run script");
}

ZTEST(modem_chat, test_script_chat_timeout_cmd)
{
	int ret;
	bool called;

	zassert_false(modem_chat_is_running(&cmd));
	zassert_ok(modem_chat_run_script_async(&cmd, &script_timeout_cmd),
		   "Failed to start script");
	zassert_true(modem_chat_is_running(&cmd));
	k_msleep(100);

	/*
	 * Script sends "AT\r\n";
	 */
	ret = modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_equal(ret, sizeof("AT\r\n") - 1);
	zassert_true(memcmp(buffer, "AT\r\n", sizeof("AT\r\n") - 1) == 0,
		     "Request not sent as expected");

	/*
	 * Modem responds OK
	 */
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);

	/*
	 * Script waits 4 seconds
	 */
	k_msleep(3000);
	zassert_equal(modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer)), 0);
	k_msleep(2000);

	/*
	 * Script sends "AT\r\n";
	 */
	ret = modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_equal(ret, sizeof("AT\r\n") - 1);
	zassert_true(memcmp(buffer, "AT\r\n", sizeof("AT\r\n") - 1) == 0,
		     "Request not sent as expected");

	/*
	 * Modem responds OK
	 */
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);
	zassert_false(modem_chat_is_running(&cmd));

	called = atomic_test_bit(&callback_called, MODEM_CHAT_UTEST_ON_SCRIPT_CALLBACK_BIT);
	zassert_true(called == true, "Script callback should have been called");
	zassert_equal(script_result, MODEM_CHAT_SCRIPT_RESULT_SUCCESS,
		      "Script should have stopped with success");
	zassert_equal(script_result_script_chat,
		      &script_timeout_cmd_cmds[ARRAY_SIZE(script_timeout_cmd_cmds) - 1],
		      "Script result callback script chat is incorrect");

	/* Assert no data was sent except the request */
	zassert_equal(modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer)), 0,
		      "Script sent too many requests");
}

ZTEST(modem_chat, test_runtime_match)
{
	int ret;
	struct modem_chat_match test_match;

	modem_chat_match_init(&test_match);

	ret = modem_chat_match_set_match(&test_match, "AT345");
	zassert_ok(ret, "Failed to set match");
	zassert_ok(strcmp(test_match.match, "AT345"), "Failed to set match");
	zassert_equal(test_match.match_size, 5, "Failed to set size of match");

	ret = modem_chat_match_set_separators(&test_match, ",*");
	zassert_ok(ret, "Failed to set match");
	zassert_ok(strcmp(test_match.separators, ",*"), "Failed to set separators");
	zassert_equal(test_match.separators_size, 2, "Failed to set size of separators");

	modem_chat_match_set_partial(&test_match, true);
	zassert_equal(test_match.partial, true);
	modem_chat_match_set_partial(&test_match, false);
	zassert_equal(test_match.partial, false);

	modem_chat_match_enable_wildcards(&test_match, true);
	zassert_equal(test_match.wildcards, true);
	modem_chat_match_enable_wildcards(&test_match, false);
	zassert_equal(test_match.wildcards, false);
}

ZTEST(modem_chat, test_runtime_script_chat)
{
	int ret;
	struct modem_chat_script_chat test_script_chat;
	struct modem_chat_match test_response_matches[2];

	modem_chat_script_chat_init(&test_script_chat);

	ret = modem_chat_script_chat_set_request(&test_script_chat, "AT345");
	zassert_ok(ret, "Failed to set request");
	zassert_ok(strcmp(test_script_chat.request, "AT345"), "Failed to set script_chat");
	zassert_equal(test_script_chat.request_size, 5, "Failed to set size of script_chat");

	ret = modem_chat_script_chat_set_response_matches(&test_script_chat,
							  test_response_matches,
							  ARRAY_SIZE(test_response_matches));
	zassert_ok(ret, "Failed to set response matches");
	zassert_equal(test_script_chat.response_matches, test_response_matches,
		      "Failed to set response_matches");
	zassert_equal(test_script_chat.response_matches_size, ARRAY_SIZE(test_response_matches),
		      "Failed to set response_matches");

	ret = modem_chat_script_chat_set_response_matches(&test_script_chat,
							  test_response_matches, 0);
	zassert_equal(ret, -EINVAL, "Should have failed to set response matches");

	ret = modem_chat_script_chat_set_response_matches(&test_script_chat, NULL, 1);
	zassert_equal(ret, -EINVAL, "Should have failed to set response matches");
}

ZTEST(modem_chat, test_runtime_script)
{
	int ret;
	struct modem_chat_script test_script;
	struct modem_chat_script_chat test_script_chats[2];
	struct modem_chat_match test_abort_matches[2];

	modem_chat_script_init(&test_script);
	zassert_equal(strlen(test_script.name), 0, "Failed to set default name");

	ret = modem_chat_script_set_script_chats(&test_script, test_script_chats,
						 ARRAY_SIZE(test_script_chats));
	zassert_ok(ret, "Failed to set script chats");
	zassert_equal(test_script.script_chats, test_script_chats,
		      "Failed to set script_chats");
	zassert_equal(test_script.script_chats_size, ARRAY_SIZE(test_script_chats),
		      "Failed to set script_chats_size");

	ret = modem_chat_script_set_script_chats(&test_script, test_script_chats, 0);
	zassert_equal(ret, -EINVAL, "Should have failed to set script chats");

	ret = modem_chat_script_set_script_chats(&test_script, NULL, 1);
	zassert_equal(ret, -EINVAL, "Should have failed to set script chats");

	ret = modem_chat_script_set_abort_matches(&test_script, test_abort_matches,
						  ARRAY_SIZE(test_abort_matches));
	zassert_ok(ret, "Failed to set abort matches");
	zassert_equal(test_script.abort_matches, test_abort_matches,
		      "Failed to set script_chats");
	zassert_equal(test_script.abort_matches_size, ARRAY_SIZE(test_abort_matches),
		      "Failed to set script_chats_size");

	ret = modem_chat_script_set_abort_matches(&test_script, test_abort_matches, 0);
	zassert_equal(ret, -EINVAL, "Should have failed to set abort matches");

	ret = modem_chat_script_set_abort_matches(&test_script, NULL, 1);
	zassert_equal(ret, -EINVAL, "Should have failed to set abort matches");
}

#if defined(CONFIG_MODEM_CHAT_COMMANDS_CONDITIONAL)
static bool test_chat_run_result;

static bool test_chat_run(void *user_data)
{
	zassert_equal(&cmd_user_data, user_data, "Unexpected user data");
	return test_chat_run_result;
}

MODEM_CHAT_MATCHES_DEFINE(partial_matches,
			  MODEM_CHAT_MATCH_INITIALIZER("ERR", "", NULL, false, false),
			  MODEM_CHAT_MATCH_INITIALIZER("OK", "", NULL, false, false));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(script_cond_cmds, MODEM_CHAT_SCRIPT_CMD_RESP("AT", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP_COND("RSP", ok_match, test_chat_run),
			      MODEM_CHAT_SCRIPT_CMD_RESP_MULT_COND("MULT", partial_matches,
								   test_chat_run),
			      MODEM_CHAT_SCRIPT_CMD_RESP_NONE_COND("NONE", 100, test_chat_run),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(cond_script, script_cond_cmds, abort_matches, on_script_result, 4);
#endif

ZTEST(modem_chat, test_script_skip_chats)
{
#if defined(CONFIG_MODEM_CHAT_COMMANDS_CONDITIONAL)

	/* Conditional commands are skipped */
	test_chat_run_result = false;
	zassert_true(modem_chat_script_run(&cmd, &cond_script) == 0, "Failed to start script");
	k_msleep(100);

	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "AT\r", sizeof("AT\r") - 1) == 0,
		     "Request not sent as expected");
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);
	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "AT\r", sizeof("AT\r") - 1) == 0,
		     "Request not sent as expected");
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);

	/* Conditional commands are run */
	test_chat_run_result = true;
	zassert_true(modem_chat_script_run(&cmd, &cond_script) == 0, "Failed to start script");
	k_msleep(100);

	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "AT\r", sizeof("AT\r") - 1) == 0,
		     "Request not sent as expected");
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);
	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "RSP\r", sizeof("RSP\r") - 1) == 0,
		     "Request not sent as expected");
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);
	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "MULT\r", sizeof("MULT\r") - 1) == 0,
		     "Request not sent as expected");
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);
	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "NONE\r", sizeof("NONE\r") - 1) == 0,
		     "Request not sent as expected");
	k_msleep(100);
	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_true(memcmp(buffer, "AT\r", sizeof("AT\r") - 1) == 0,
		     "Request not sent as expected");
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);
#else
	ztest_test_skip();
#endif
}

/*************************************************************************************************/
/*                                         Test suite                                            */
/*************************************************************************************************/
ZTEST(modem_chat, test_script_user_data_override)
{
	zassert_ok(modem_chat_script_run(&cmd, &script_user_data_override));
	k_msleep(100);
	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_mem_equal(buffer, "AT\r", sizeof("AT\r") - 1);

	/* Response matches receive the script user data, unsolicited matches the chat's */
	modem_backend_mock_put(&mock, "RDY\r\n", sizeof("RDY\r\n") - 1);
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);
	zassert_equal_ptr(&cmd_user_data, rdy_user_data);
	zassert_equal_ptr(&script_user_data, match_user_data);

	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_mem_equal(buffer, "AT\r", sizeof("AT\r") - 1);
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);
	zassert_equal(MODEM_CHAT_SCRIPT_RESULT_SUCCESS, script_result);
	zassert_equal_ptr(&script_user_data, script_result_user_data);

	/* Abort matches also receive the script user data */
	match_user_data = NULL;
	zassert_ok(modem_chat_script_run(&cmd, &script_user_data_override));
	k_msleep(100);
	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	modem_backend_mock_put(&mock, "ERROR\r\n", sizeof("ERROR\r\n") - 1);
	k_msleep(100);
	zassert_equal(MODEM_CHAT_SCRIPT_RESULT_ABORT, script_result);
	zassert_equal_ptr(&script_user_data, match_user_data);
	zassert_equal_ptr(&script_user_data, script_result_user_data);

	/* Scripts without user data still use the chat user data */
	zassert_ok(modem_chat_script_run(&cmd, &script_echo));
	k_msleep(100);
	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	modem_backend_mock_put(&mock, at_echo_data, sizeof(at_echo_data));
	k_msleep(100);
	zassert_equal(MODEM_CHAT_SCRIPT_RESULT_SUCCESS, script_result);
	zassert_equal_ptr(&cmd_user_data, script_result_user_data);
}

#if defined(CONFIG_MODEM_CHAT_COMMANDS_CONDITIONAL)
static void *run_check_user_data;

static bool test_chat_run_record(void *user_data)
{
	run_check_user_data = user_data;
	return false;
}

MODEM_CHAT_SCRIPT_CMDS_DEFINE(script_user_data_cond_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP_COND("SKIP", ok_match,
							      test_chat_run_record),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT", ok_match));

static const struct modem_chat_script script_user_data_cond = {
	.name = "script_user_data_cond",
	.script_chats = script_user_data_cond_cmds,
	.script_chats_size = ARRAY_SIZE(script_user_data_cond_cmds),
	.abort_matches = abort_matches,
	.abort_matches_size = ARRAY_SIZE(abort_matches),
	.callback = on_script_result,
	.timeout = 4,
	.user_data = &script_user_data,
};
#endif

ZTEST(modem_chat, test_script_user_data_run_check)
{
#if defined(CONFIG_MODEM_CHAT_COMMANDS_CONDITIONAL)
	run_check_user_data = NULL;
	zassert_ok(modem_chat_script_run(&cmd, &script_user_data_cond));
	k_msleep(100);
	zassert_equal_ptr(&script_user_data, run_check_user_data);

	modem_backend_mock_get(&mock, buffer, ARRAY_SIZE(buffer));
	zassert_mem_equal(buffer, "AT\r", sizeof("AT\r") - 1);
	modem_backend_mock_put(&mock, ok_response, sizeof(ok_response) - 1);
	k_msleep(100);
	zassert_equal(MODEM_CHAT_SCRIPT_RESULT_SUCCESS, script_result);
#else
	ztest_test_skip();
#endif
}

ZTEST_SUITE(modem_chat, NULL, test_modem_chat_setup, test_modem_chat_before, test_modem_chat_after,
	    NULL);
