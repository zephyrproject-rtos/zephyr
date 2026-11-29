/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/modem/modem_cellular.h>

#define DT_DRV_COMPAT u_blox_sara_r4

MODEM_CELLULAR_COMMON_CHAT_MATCHES();

MODEM_CHAT_MATCHES_DEFINE(u_blox_sara_r4_unsol, MODEM_CELLULAR_COMMON_UNSOL_MATCHES);

/* AT+UGPRF must be sent before AT+CMUX */
/* clang-format off */
MODEM_CHAT_SCRIPT_CMDS_DEFINE(
	u_blox_sara_r4_init_chat_script_cmds, MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100),
	MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100), MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100),
	MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100), MODEM_CHAT_SCRIPT_CMD_RESP("ATE0", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CSGT=1,\"APP RDY\"", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CFUN=4", ok_match),
	IF_ENABLED(CONFIG_MODEM_CELLULAR_U_BLOX_SARA_R4_GNSS,
		   (MODEM_CHAT_SCRIPT_CMD_RESP("AT+UGPRF=2", ok_match),))
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CMEE=1", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CREG=1", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CGREG=1", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CEREG=1", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CREG?", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CEREG?", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CGREG?", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGMI", cgmi_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGMR", cgmr_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CIMI", cimi_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CCID", ccid_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGSN", imei_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGMM", cgmm_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CMUX=0,0,5," STRINGIFY(CONFIG_MODEM_CMUX_MTU), ok_match));
/* clang-format on */

MODEM_CHAT_SCRIPT_DEFINE(u_blox_sara_r4_init_chat_script, u_blox_sara_r4_init_chat_script_cmds,
			 abort_matches, modem_cellular_chat_callback_handler, 10);

#if defined(CONFIG_MODEM_CELLULAR_U_BLOX_SARA_R4_GNSS)
MODEM_CHAT_MATCHES_DEFINE(u_blox_sara_r4_gnss_abort_matches, MODEM_CHAT_MATCH("ERROR", "", NULL),
			  MODEM_CHAT_MATCH("+CME ERROR: ", "", NULL));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(u_blox_sara_r4_gnss_power_on_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+UGPS=1,0,15", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(u_blox_sara_r4_gnss_power_on_chat_script,
			 u_blox_sara_r4_gnss_power_on_chat_script_cmds,
			 u_blox_sara_r4_gnss_abort_matches, modem_cellular_chat_callback_handler,
			 10);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(u_blox_sara_r4_gnss_power_off_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+UGPS=0", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(u_blox_sara_r4_gnss_power_off_chat_script,
			 u_blox_sara_r4_gnss_power_off_chat_script_cmds,
			 u_blox_sara_r4_gnss_abort_matches, modem_cellular_chat_callback_handler,
			 10);
#endif

MODEM_CHAT_SCRIPT_CMDS_DEFINE(u_blox_sara_r4_dial_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP_MULT(
				"AT+CGACT=0," STRINGIFY(CONFIG_MODEM_CELLULAR_PDP_CONTEXT_ID),
				allow_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CFUN=1", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP_NONE(
				"ATD*99***" STRINGIFY(CONFIG_MODEM_CELLULAR_PDP_CONTEXT_ID) "#",
				0));

MODEM_CHAT_SCRIPT_DEFINE(u_blox_sara_r4_dial_chat_script, u_blox_sara_r4_dial_chat_script_cmds,
			 dial_abort_matches, modem_cellular_chat_callback_handler, 10);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(u_blox_sara_r4_periodic_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CREG?", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CEREG?", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CGREG?", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(u_blox_sara_r4_periodic_chat_script,
			 u_blox_sara_r4_periodic_chat_script_cmds, abort_matches,
			 modem_cellular_chat_callback_handler, 4);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(u_blox_sara_r4_shutdown_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100),
			      MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100),
			      MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CFUN=4", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CPWROFF", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(u_blox_sara_r4_shutdown_chat_script,
			 u_blox_sara_r4_shutdown_chat_script_cmds, abort_matches,
			 modem_cellular_chat_callback_handler, 15);

static const struct modem_cellular_vendor_config_common u_blox_sara_r4_vendor = {
	/* clang-format off */
	.scripts = {
		.init = &u_blox_sara_r4_init_chat_script,
#if defined(CONFIG_MODEM_CELLULAR_U_BLOX_SARA_R4_GNSS)
		.gnss_power_on = &u_blox_sara_r4_gnss_power_on_chat_script,
		.gnss_power_off = &u_blox_sara_r4_gnss_power_off_chat_script,
#endif
		.dial = &u_blox_sara_r4_dial_chat_script,
		.periodic = &u_blox_sara_r4_periodic_chat_script,
		.shutdown = &u_blox_sara_r4_shutdown_chat_script,
	},
	.unsol_matches = {
		.matches = u_blox_sara_r4_unsol,
		.size = ARRAY_SIZE(u_blox_sara_r4_unsol),
	},
	/* clang-format on */
	.chat_delimiter = "\r",
	.chat_filter = "\n",
	.baudrate_update_delay_ms = 300,
	.reset_power_on_delay_ms = 500,
	.power_pulse_duration_ms = 1500,
	.reset_pulse_duration_ms = 100,
	.startup_time_ms = 10000,
	.shutdown_time_ms = 5000,
};

#define MODEM_CELLULAR_DEVICE_U_BLOX_SARA_R4(inst)                                                 \
	MODEM_DT_INST_PPP_DEFINE(inst, MODEM_CELLULAR_INST_NAME(ppp, inst), NULL, 1500, 64);       \
                                                                                                   \
	MODEM_CELLULAR_COMMON_BAUDRATE_CHAT_SCRIPT(inst);                                          \
                                                                                                   \
	static const struct modem_cellular_vendor_config_inst MODEM_CELLULAR_INST_NAME(            \
		vendor_config_inst, inst) = {                                                      \
		MODEM_CELLULAR_VENDOR_CONFIG_INST_TARGET_BAUDRATE(inst),                           \
	};                                                                                         \
                                                                                                   \
	static const struct modem_cellular_vendor_config MODEM_CELLULAR_INST_NAME(vendor_config,   \
										  inst) = {        \
		.common = &u_blox_sara_r4_vendor,                                                  \
		.instance = &MODEM_CELLULAR_INST_NAME(vendor_config_inst, inst),                   \
	};                                                                                         \
                                                                                                   \
	static struct modem_cellular_data MODEM_CELLULAR_INST_NAME(data, inst);                    \
                                                                                                   \
	MODEM_CELLULAR_DEFINE_AND_INIT_USER_PIPES(inst, (gnss_pipe, 3))                            \
                                                                                                   \
	MODEM_CELLULAR_DEFINE_INSTANCE(inst, &MODEM_CELLULAR_INST_NAME(vendor_config, inst))

DT_INST_FOREACH_STATUS_OKAY(MODEM_CELLULAR_DEVICE_U_BLOX_SARA_R4)
