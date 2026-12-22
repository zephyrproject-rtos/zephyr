/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/modem/modem_cellular.h>

#define DT_DRV_COMPAT simcom_a76xx

MODEM_CELLULAR_COMMON_CHAT_MATCHES();

MODEM_CHAT_MATCHES_DEFINE(simcom_a76xx_unsol, MODEM_CELLULAR_COMMON_UNSOL_MATCHES);

/* Without a SIM, or with a SIM not initialized yet, AT+CIMI and AT+CICCID answer
 * +CME ERROR, as AT+CMEE=1 enables extended errors. The init script goes on without the
 * identity of the SIM then, as the modem is still of use without one, for example for GNSS.
 */
MODEM_CHAT_MATCHES_DEFINE(simcom_a76xx_init_cimi_match,
			  MODEM_CHAT_MATCH_INITIALIZER("", "", modem_cellular_chat_on_imsi, false,
						       true),
			  MODEM_CHAT_MATCH("OK", "", NULL), MODEM_CHAT_MATCH("ERROR", "", NULL),
			  MODEM_CHAT_MATCH("+CME ERROR", "", NULL));

MODEM_CHAT_MATCHES_DEFINE(simcom_a76xx_init_iccid_match,
			  MODEM_CHAT_MATCH_INITIALIZER("+ICCID: ", "", modem_cellular_chat_on_iccid,
						       false, true),
			  MODEM_CHAT_MATCH("OK", "", NULL), MODEM_CHAT_MATCH("ERROR", "", NULL),
			  MODEM_CHAT_MATCH("+CME ERROR", "", NULL));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(
	simcom_a76xx_init_chat_script_cmds, MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100),
	MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100), MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100),
	MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 100), MODEM_CHAT_SCRIPT_CMD_RESP("ATE0", ok_match),
	/* Power on the GNSS module.
	 * We need to do this early, otherwise it does not work when
	 * doing it later (e.g. from a user pipe).
	 */
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGNSSPWR=1", allow_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CFUN=4", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CMEE=1", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CREG=1", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CGREG=1", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CEREG=1", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CREG?", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CEREG?", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CGREG?", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGSN", imei_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGMM", cgmm_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CIMI", simcom_a76xx_init_cimi_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CICCID", simcom_a76xx_init_iccid_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT+CMUX=0,0,5," STRINGIFY(CONFIG_MODEM_CMUX_MTU), 300));

MODEM_CHAT_SCRIPT_DEFINE(simcom_a76xx_init_chat_script, simcom_a76xx_init_chat_script_cmds,
			 abort_matches, modem_cellular_chat_callback_handler, 10);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(simcom_a76xx_dial_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP_MULT(
				"AT+CGACT=0," STRINGIFY(CONFIG_MODEM_CELLULAR_PDP_CONTEXT_ID),
				allow_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CFUN=1", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP(
				"ATD*99***" STRINGIFY(CONFIG_MODEM_CELLULAR_PDP_CONTEXT_ID) "#",
				connect_match));

MODEM_CHAT_SCRIPT_DEFINE(simcom_a76xx_dial_chat_script, simcom_a76xx_dial_chat_script_cmds,
			 dial_abort_matches, modem_cellular_chat_callback_handler, 10);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(simcom_a76xx_periodic_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CREG?", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CEREG?", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CGREG?", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(simcom_a76xx_periodic_chat_script, simcom_a76xx_periodic_chat_script_cmds,
			 abort_matches, modem_cellular_chat_callback_handler, 4);

/* The A7663E answers AT*SELECTSIMSLOT? with "*SELECTUSIM: <slot>" */
MODEM_CELLULAR_OK_CHAT_MATCH_DEFINE(simcom_a76xx_selectusim_match, "*SELECTUSIM: ", "",
				    modem_cellular_chat_on_sim_slot);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(simcom_a76xx_sim_query_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT*SELECTSIMSLOT?",
							      simcom_a76xx_selectusim_match));

MODEM_CHAT_SCRIPT_DEFINE(simcom_a76xx_sim_query_chat_script,
			 simcom_a76xx_sim_query_chat_script_cmds, abort_matches,
			 modem_cellular_chat_callback_handler, 5);

/* AT*SELECTSIMSLOT is sent with the radio off */
MODEM_CHAT_SCRIPT_CMDS_DEFINE(simcom_a76xx_sim_deactivate_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CFUN=4", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(simcom_a76xx_sim_deactivate_chat_script,
			 simcom_a76xx_sim_deactivate_chat_script_cmds, abort_matches,
			 modem_cellular_chat_callback_handler, 15);

/* After AT*SELECTSIMSLOT, the modem reports +CPIN: SIM REMOVED, and +CPIN: READY once the
 * SIM of the selected interface is initialized. Until then, a +CME ERROR or +CPIN: SIM
 * REMOVED fails the script, and the driver runs it again. The radio stays off.
 */
MODEM_CHAT_MATCH_DEFINE(simcom_a76xx_cpin_ready_match, "+CPIN: READY", "", NULL);

MODEM_CHAT_MATCHES_DEFINE(simcom_a76xx_sim_activate_abort_matches,
			  MODEM_CHAT_MATCH("ERROR", "", NULL),
			  MODEM_CHAT_MATCH("+CME ERROR", "", NULL),
			  MODEM_CHAT_MATCH("+CPIN: SIM REMOVED", "", NULL));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(simcom_a76xx_sim_activate_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CPIN?", simcom_a76xx_cpin_ready_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CIMI", cimi_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CICCID", iccid_match));

MODEM_CHAT_SCRIPT_DEFINE(simcom_a76xx_sim_activate_chat_script,
			 simcom_a76xx_sim_activate_chat_script_cmds,
			 simcom_a76xx_sim_activate_abort_matches,
			 modem_cellular_chat_callback_handler, 15);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(simcom_a76xx_shutdown_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CPOF", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(simcom_a76xx_shutdown_chat_script, simcom_a76xx_shutdown_chat_script_cmds,
			 abort_matches, modem_cellular_chat_callback_handler, 15);

static const struct modem_cellular_vendor_config_common simcom_a76xx_vendor = {
	/* clang-format off */
	.scripts = {
		.init = &simcom_a76xx_init_chat_script,
		.dial = &simcom_a76xx_dial_chat_script,
		.periodic = &simcom_a76xx_periodic_chat_script,
		.shutdown = &simcom_a76xx_shutdown_chat_script,
		.sim_deactivate = &simcom_a76xx_sim_deactivate_chat_script,
		.sim_activate = &simcom_a76xx_sim_activate_chat_script,
	},
	.unsol_matches = {
		.matches = simcom_a76xx_unsol,
		.size = ARRAY_SIZE(simcom_a76xx_unsol),
	},
	/* The modem stores the selected SIM interface in non-volatile memory */
	.sim_select = {
		.select_cmd = "AT*SELECTSIMSLOT=%u,0",
		.query = &simcom_a76xx_sim_query_chat_script,
	},
	/* clang-format on */
	.chat_delimiter = "\r",
	.chat_filter = "\n",
	.baudrate_update_delay_ms = 300,
	.reset_power_on_delay_ms = 500,
	.power_pulse_duration_ms = 500,
	.reset_pulse_duration_ms = 2500,
	.cmux_disconnect_timeout_ms = 100,
	.startup_time_ms = 20000,
	.shutdown_time_ms = 5000,
};

#define MODEM_CELLULAR_DEVICE_SIMCOM_A76XX(inst)                                                   \
	MODEM_DT_INST_PPP_DEFINE(inst, MODEM_CELLULAR_INST_NAME(ppp, inst), NULL, 1500, 64);       \
                                                                                                   \
	static const struct modem_cellular_vendor_config MODEM_CELLULAR_INST_NAME(vendor_config,   \
										  inst) = {        \
		.common = &simcom_a76xx_vendor,                                                    \
	};                                                                                         \
                                                                                                   \
	static struct modem_cellular_data MODEM_CELLULAR_INST_NAME(data, inst);                    \
                                                                                                   \
	MODEM_CELLULAR_DEFINE_AND_INIT_USER_PIPES(inst, (user_pipe_0, 3), (user_pipe_1, 4))        \
                                                                                                   \
	MODEM_CELLULAR_DEFINE_INSTANCE(inst, &MODEM_CELLULAR_INST_NAME(vendor_config, inst))

DT_INST_FOREACH_STATUS_OKAY(MODEM_CELLULAR_DEVICE_SIMCOM_A76XX)
