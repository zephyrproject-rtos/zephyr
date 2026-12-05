/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/modem/modem_cellular.h>

#include <stdlib.h>
#include <string.h>

static void quectel_eg2x_g_on_qeng(struct modem_chat *chat, char **argv, uint16_t argc,
				   void *user_data);

MODEM_CELLULAR_COMMON_CHAT_MATCHES();

MODEM_CHAT_MATCHES_DEFINE(quectel_eg2x_g_unsol, MODEM_CELLULAR_COMMON_UNSOL_MATCHES,
			  MODEM_CHAT_MATCH("+QENG: ", ",", quectel_eg2x_g_on_qeng));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(
	quectel_eg2x_g_init_chat_script_cmds, MODEM_CHAT_SCRIPT_CMD_RESP("ATE0", ok_match),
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
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGMI", cgmi_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGMR", cgmr_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CIMI", cimi_match));

MODEM_CHAT_SCRIPT_DEFINE(quectel_eg2x_g_init_chat_script, quectel_eg2x_g_init_chat_script_cmds,
			 abort_matches, modem_cellular_chat_callback_handler, 10);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(quectel_eg2x_g_dial_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP_MULT(
				"AT+CGACT=0," STRINGIFY(CONFIG_MODEM_CELLULAR_PDP_CONTEXT_ID),
				allow_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CFUN=1", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP(
				"ATD*99***" STRINGIFY(CONFIG_MODEM_CELLULAR_PDP_CONTEXT_ID) "#",
				connect_match));

MODEM_CHAT_SCRIPT_DEFINE(quectel_eg2x_g_dial_chat_script, quectel_eg2x_g_dial_chat_script_cmds,
			 dial_abort_matches, modem_cellular_chat_callback_handler, 10);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(quectel_eg2x_g_periodic_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CREG?", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CEREG?", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CGREG?", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CSQ", csq_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+QENG=\"servingcell\"", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(quectel_eg2x_g_periodic_chat_script,
			 quectel_eg2x_g_periodic_chat_script_cmds, abort_matches,
			 modem_cellular_chat_callback_handler, 4);

/*
 * Field positions in the LTE serving-cell report:
 * +QENG: "servingcell",<state>,"LTE",<is_tdd>,<mcc>,<mnc>,<cellid>,<pcid>,
 *        <earfcn>,<freq_band_ind>,<ul_bw>,<dl_bw>,<tac>,<rsrp>,<rsrq>,...
 * argv[0] is the "+QENG: " prefix, so field N is argv[N]. Other RATs use a
 * different layout and are ignored (see the RAT guard below).
 */

/* RAT token as it appears in argv, i.e. with the QENG surrounding quotes. */
#define QENG_LTE_RAT_TOKEN "\"LTE\""

enum {
	QENG_LTE_RAT = 3,
	QENG_LTE_MCC = 5,
	QENG_LTE_MNC = 6,
	QENG_LTE_CELLID = 7,
	QENG_LTE_PCID = 8,
	QENG_LTE_EARFCN = 9,
	QENG_LTE_BAND = 10,
	QENG_LTE_TAC = 13,
	QENG_LTE_RSRP = 14,
	QENG_LTE_RSRQ = 15,
	QENG_LTE_MIN_ARGC = 16,
};

static void quectel_eg2x_g_on_qeng(struct modem_chat *chat, char **argv, uint16_t argc,
				   void *user_data)
{
	struct modem_cellular_data *data = (struct modem_cellular_data *)user_data;
	struct cellular_evt_network_status evt = {
		.status = data->registration_status_lte,
		/* Only LTE reports pass the guard below; AT+CEREG=1 reports no AcT */
		.access_tech = CELLULAR_ACCESS_TECHNOLOGY_E_UTRAN,
	};

	/*
	 * Only the LTE report carries the fields below; a shorter line (state
	 * SEARCH/LIMSRV) or a non-LTE RAT has a different layout.
	 */
	if (argc < QENG_LTE_MIN_ARGC || strcmp(argv[QENG_LTE_RAT], QENG_LTE_RAT_TOKEN) != 0) {
		return;
	}

	/* mcc/mnc are decimal, cellid/tac hexadecimal, all unquoted. */
	evt.cell.lte.mcc = (uint16_t)strtoul(argv[QENG_LTE_MCC], NULL, 10);
	evt.cell.lte.mnc = (uint16_t)strtoul(argv[QENG_LTE_MNC], NULL, 10);
	evt.cell.lte.gci = (uint32_t)strtoul(argv[QENG_LTE_CELLID], NULL, 16);
	evt.cell.lte.phys_cell_id = (uint16_t)strtoul(argv[QENG_LTE_PCID], NULL, 10);
	evt.cell.lte.earfcn = (uint32_t)strtoul(argv[QENG_LTE_EARFCN], NULL, 10);
	evt.cell.lte.band = (uint16_t)strtoul(argv[QENG_LTE_BAND], NULL, 10);
	evt.cell.lte.tac = (uint32_t)strtoul(argv[QENG_LTE_TAC], NULL, 16);
	evt.cell.lte.rsrp = (int16_t)strtol(argv[QENG_LTE_RSRP], NULL, 10);
	evt.cell.lte.rsrq = (int8_t)strtol(argv[QENG_LTE_RSRQ], NULL, 10);

	modem_cellular_emit_network_status(data, &evt);
}

static const struct modem_cellular_vendor_config_common quectel_eg2x_g_vendor = {
	/* clang-format off */
	.scripts = {
		.dial = &quectel_eg2x_g_dial_chat_script,
		.periodic = &quectel_eg2x_g_periodic_chat_script,
	},
	.unsol_matches = {
		.matches = quectel_eg2x_g_unsol,
		.size = ARRAY_SIZE(quectel_eg2x_g_unsol),
	},
	/* clang-format on */
	.chat_delimiter = "\r",
	.chat_filter = "\n",
	.baudrate_update_delay_ms = 1000,
	.reset_power_on_delay_ms = 500,
	.power_pulse_duration_ms = 1500,
	.reset_pulse_duration_ms = 500,
	.startup_time_ms = 15000,
	.shutdown_time_ms = 5000,
};

/* AT+CMUX <port_speed> values for each supported baudrate */
#define QUECTEL_CMUX_PORT_SPEED_9600   "1"
#define QUECTEL_CMUX_PORT_SPEED_19200  "2"
#define QUECTEL_CMUX_PORT_SPEED_38400  "3"
#define QUECTEL_CMUX_PORT_SPEED_57600  "4"
#define QUECTEL_CMUX_PORT_SPEED_115200 "5"
#define QUECTEL_CMUX_PORT_SPEED_230400 "6"
#define QUECTEL_CMUX_PORT_SPEED_460800 "7"
#define QUECTEL_CMUX_PORT_SPEED_921600 "8"

/* Convert the devicetree baudrate (falling back to the bus speed) to the CMUX port speed string.
 * An unsupported bus speed fails to compile on the undefined identifier.
 */
#define QUECTEL_CMUX_PORT_SPEED(inst)                                                              \
	UTIL_CAT(                                                                                  \
		QUECTEL_CMUX_PORT_SPEED_,                                                          \
		DT_INST_PROP_OR(inst, target_baudrate, DT_PROP(DT_INST_BUS(inst), current_speed)))

/*
 * Enable hardware flow control before the common init script, so that all further traffic on the
 * UART runs with RTS/CTS. Only instances whose UART has `hw-flow-control` run the script.
 */
#define QUECTEL_HAS_FLOW_CONTROL(inst) DT_PROP_OR(DT_INST_BUS(inst), hw_flow_control, 0)

#define QUECTEL_INIT_FLOW_CONTROL_SCRIPT(inst)                                                     \
	IF_ENABLED(QUECTEL_HAS_FLOW_CONTROL(inst), (                                               \
		MODEM_CHAT_SCRIPT_CMDS_DEFINE(                                                     \
			MODEM_CELLULAR_INST_NAME(flow_control_cmds, inst),                         \
			MODEM_CHAT_SCRIPT_CMD_RESP("ATE0", ok_match),                              \
			MODEM_CHAT_SCRIPT_CMD_RESP("AT+IFC=2,2", ok_match));                       \
		_MODEM_CELLULAR_CHAT_SCRIPT_DEFINE(                                                \
			MODEM_CELLULAR_INST_NAME(flow_control_script, inst),                       \
			MODEM_CELLULAR_INST_NAME(flow_control_cmds, inst), abort_matches,          \
			modem_cellular_chat_callback_handler, 10);))

/*
 * AT+CMUX <port_speed> is specified in 3GPP TS 27.007 defining values 1..6 (up to 230400);
 * the EG2X-G accepts vendor values for higher rates. The modem moves its multiplexer UART
 * to the named rate on CMUX entry, so it must track the host rate selected by devicetree.
 */
#define QUECTEL_INIT_CMUX_SCRIPT(inst)                                                             \
	MODEM_CHAT_SCRIPT_CMDS_DEFINE(                                                             \
		MODEM_CELLULAR_INST_NAME(cmux_cmds, inst),                                         \
		MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT+CMUX=0,0," QUECTEL_CMUX_PORT_SPEED(            \
			inst) "," STRINGIFY(CONFIG_MODEM_CMUX_MTU) ",10,3,30,10,2", 100));         \
	_MODEM_CELLULAR_CHAT_SCRIPT_DEFINE(MODEM_CELLULAR_INST_NAME(cmux_script, inst),            \
					   MODEM_CELLULAR_INST_NAME(cmux_cmds, inst),              \
					   abort_matches, modem_cellular_chat_callback_handler, 10);

#define MODEM_CELLULAR_DEVICE_QUECTEL_EG2X_G(inst)                                                 \
	MODEM_DT_INST_PPP_DEFINE(inst, MODEM_CELLULAR_INST_NAME(ppp, inst), NULL, 1500, 64);       \
                                                                                                   \
	MODEM_CELLULAR_COMMON_BAUDRATE_CHAT_SCRIPT(inst);                                          \
	QUECTEL_INIT_FLOW_CONTROL_SCRIPT(inst)                                                     \
	QUECTEL_INIT_CMUX_SCRIPT(inst);                                                            \
                                                                                                   \
	static const struct modem_chat_script *MODEM_CELLULAR_INST_NAME(init_scripts, inst)[] = {  \
		IF_ENABLED(QUECTEL_HAS_FLOW_CONTROL(inst),                                         \
			   (&MODEM_CELLULAR_INST_NAME(flow_control_script, inst),))                \
		&quectel_eg2x_g_init_chat_script,                                                  \
		&MODEM_CELLULAR_INST_NAME(cmux_script, inst),                                      \
	};                                                                                         \
                                                                                                   \
	static const struct modem_cellular_vendor_config_inst MODEM_CELLULAR_INST_NAME(            \
		vendor_config_inst, inst) = {                                                      \
		.multi_init = MODEM_CELLULAR_INST_NAME(init_scripts, inst),                        \
		.multi_init_num = ARRAY_SIZE(MODEM_CELLULAR_INST_NAME(init_scripts, inst)),        \
		MODEM_CELLULAR_VENDOR_CONFIG_INST_TARGET_BAUDRATE(inst),                           \
	};                                                                                         \
                                                                                                   \
	static const struct modem_cellular_vendor_config MODEM_CELLULAR_INST_NAME(vendor_config,   \
										  inst) = {        \
		.common = &quectel_eg2x_g_vendor,                                                  \
		.instance = &MODEM_CELLULAR_INST_NAME(vendor_config_inst, inst),                   \
	};                                                                                         \
                                                                                                   \
	static struct modem_cellular_data MODEM_CELLULAR_INST_NAME(data, inst);                    \
                                                                                                   \
	MODEM_CELLULAR_DEFINE_AND_INIT_USER_PIPES(inst, (user_pipe_0, 3), (user_pipe_1, 4))        \
                                                                                                   \
	MODEM_CELLULAR_DEFINE_INSTANCE(inst, &MODEM_CELLULAR_INST_NAME(vendor_config, inst))

#define DT_DRV_COMPAT quectel_eg21_g
DT_INST_FOREACH_STATUS_OKAY(MODEM_CELLULAR_DEVICE_QUECTEL_EG2X_G)
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT quectel_eg25_g
DT_INST_FOREACH_STATUS_OKAY(MODEM_CELLULAR_DEVICE_QUECTEL_EG2X_G)
#undef DT_DRV_COMPAT
