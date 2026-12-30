/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/modem/modem_cellular.h>

#include <stdlib.h>

#define DT_DRV_COMPAT telit_le910c1tx

/* Order must match the `sim-detect` devicetree enum */
enum telit_le910c1tx_sim_detect {
	TELIT_LE910C1TX_SIM_DETECT_ACTIVE_LOW,
	TELIT_LE910C1TX_SIM_DETECT_ACTIVE_HIGH,
	TELIT_LE910C1TX_SIM_DETECT_FORCE_PRESENT,
	TELIT_LE910C1TX_SIM_DETECT_UNCHANGED,
};

/* AT#SIMDET modes */
#define TELIT_LE910C1TX_SIMDET_FORCE_PRESENT 1
#define TELIT_LE910C1TX_SIMDET_SIMIN_PIN     2

struct telit_le910c1tx_config {
	/** UART bus is configured with RTS/CTS hardware flow control */
	bool bus_has_hwfc;
	/** SIM detection configuration */
	enum telit_le910c1tx_sim_detect sim_detect;
};

struct telit_le910c1tx_data {
	/** Common modem data */
	struct modem_cellular_data data;
	/** Current AT#SIMDET mode reported by the modem */
	int simdet_mode;
};
BUILD_ASSERT(offsetof(struct telit_le910c1tx_data, data) == 0,
	     "Common data must be at start of struct");

static bool telit_le910c1tx_cflo_required(void *user_data);
static void telit_le910c1tx_on_simdet(struct modem_chat *chat, char **argv, uint16_t argc,
				      void *user_data);
static bool telit_le910c1tx_sim_detect_active_low(void *user_data);
static bool telit_le910c1tx_sim_detect_active_high(void *user_data);
static bool telit_le910c1tx_sim_detect_configured(void *user_data);
static bool telit_le910c1tx_simdet_pin_required(void *user_data);
static bool telit_le910c1tx_simdet_force_present_required(void *user_data);
static bool telit_le910c1tx_simdet_required(void *user_data);

MODEM_CELLULAR_COMMON_CHAT_MATCHES();

MODEM_CHAT_MATCHES_DEFINE(telit_le910c1tx_unsol, MODEM_CELLULAR_COMMON_UNSOL_MATCHES);

MODEM_CELLULAR_OK_CHAT_MATCH_DEFINE(telit_le910c1tx_simdet_match, "#SIMDET: ", ",",
				    telit_le910c1tx_on_simdet);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(
	telit_le910c1tx_init_chat_script_cmds, MODEM_CHAT_SCRIPT_CMD_RESP("ATE0", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_COND("AT#CFLO=1", ok_match, telit_le910c1tx_cflo_required),
	/* Commands sent immediately after enabling command mode flow control are
	 * occasionally dropped without a response. Send a sacrificial command.
	 */
	MODEM_CHAT_SCRIPT_CMD_RESP_NONE_COND("AT", 100, telit_le910c1tx_cflo_required),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT#STIA=0", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_COND("AT#SIMINCFG=0,0", ok_match,
					telit_le910c1tx_sim_detect_active_low),
	MODEM_CHAT_SCRIPT_CMD_RESP_COND("AT#SIMINCFG=0,1", ok_match,
					telit_le910c1tx_sim_detect_active_high),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT_COND("AT#SIMDET?", telit_le910c1tx_simdet_match,
					     telit_le910c1tx_sim_detect_configured),
	MODEM_CHAT_SCRIPT_CMD_RESP_COND("AT#SIMDET=2", ok_match,
					telit_le910c1tx_simdet_pin_required),
	MODEM_CHAT_SCRIPT_CMD_RESP_COND("AT#SIMDET=1", ok_match,
					telit_le910c1tx_simdet_force_present_required),
	/* Delay required for changes to AT#SIMDET */
	MODEM_CHAT_SCRIPT_CMD_RESP_NONE_COND("", 5000, telit_le910c1tx_simdet_required),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+ICCID", iccid_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CIMI", cimi_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CFUN=4", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CMEE=1", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CGREG=2", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CEREG=2", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGSN", imei_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGMM", cgmm_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGMI", cgmi_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGMR", cgmr_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CFUN=1", ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT", 5000),
	MODEM_CHAT_SCRIPT_CMD_RESP_NONE("AT+CMUX=0,0,5," STRINGIFY(CONFIG_MODEM_CMUX_MTU), 1000));

/* Timeout accounts for the optional AT#SIMDET delay */
MODEM_CHAT_SCRIPT_DEFINE(telit_le910c1tx_init_chat_script, telit_le910c1tx_init_chat_script_cmds,
			 abort_matches, modem_cellular_chat_callback_handler, 15);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(telit_le910c1tx_network_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("ATE0", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CEREG=2", ok_match),
			      /* V.24 RTS/DTR control can reset the CFUN state back to 4 */
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CFUN=1", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(telit_le910c1tx_network_chat_script,
			 telit_le910c1tx_network_chat_script_cmds, abort_matches,
			 modem_cellular_chat_callback_handler, 10);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(telit_le910c1tx_dial_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP_NONE(
				"ATD*99***" STRINGIFY(CONFIG_MODEM_CELLULAR_PDP_CONTEXT_ID) "#",
				0));

MODEM_CHAT_SCRIPT_DEFINE(telit_le910c1tx_dial_chat_script, telit_le910c1tx_dial_chat_script_cmds,
			 dial_abort_matches, modem_cellular_chat_callback_handler, 10);

MODEM_CHAT_SCRIPT_CMDS_DEFINE(telit_le910c1tx_periodic_chat_script_cmds,
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CGREG?", ok_match),
			      MODEM_CHAT_SCRIPT_CMD_RESP("AT+CEREG?", ok_match));

MODEM_CHAT_SCRIPT_DEFINE(telit_le910c1tx_periodic_chat_script,
			 telit_le910c1tx_periodic_chat_script_cmds, abort_matches,
			 modem_cellular_chat_callback_handler, 4);

static bool telit_le910c1tx_cflo_required(void *user_data)
{
	struct modem_cellular_data *data = (struct modem_cellular_data *)user_data;
	const struct modem_cellular_config *config = data->dev->config;
	const struct telit_le910c1tx_config *vendor_config = config->vendor->vendor_inst;

	/* Only enable flow control if the bus supports it */
	return vendor_config->bus_has_hwfc;
}

static enum telit_le910c1tx_sim_detect telit_le910c1tx_sim_detect_get(void *user_data)
{
	struct modem_cellular_data *data = (struct modem_cellular_data *)user_data;
	const struct modem_cellular_config *config = data->dev->config;
	const struct telit_le910c1tx_config *vendor_config = config->vendor->vendor_inst;

	return vendor_config->sim_detect;
}

static bool telit_le910c1tx_sim_detect_active_low(void *user_data)
{
	return telit_le910c1tx_sim_detect_get(user_data) == TELIT_LE910C1TX_SIM_DETECT_ACTIVE_LOW;
}

static bool telit_le910c1tx_sim_detect_active_high(void *user_data)
{
	return telit_le910c1tx_sim_detect_get(user_data) == TELIT_LE910C1TX_SIM_DETECT_ACTIVE_HIGH;
}

static bool telit_le910c1tx_sim_detect_configured(void *user_data)
{
	return telit_le910c1tx_sim_detect_get(user_data) != TELIT_LE910C1TX_SIM_DETECT_UNCHANGED;
}

static void telit_le910c1tx_on_simdet(struct modem_chat *chat, char **argv, uint16_t argc,
				      void *user_data)
{
	struct modem_cellular_data *data = (struct modem_cellular_data *)user_data;
	struct telit_le910c1tx_data *vendor_data =
		CONTAINER_OF(data, struct telit_le910c1tx_data, data);

	/* Response format is #SIMDET: <mode>,<simin> */
	vendor_data->simdet_mode = (argc >= 2) ? strtol(argv[1], NULL, 10) : -1;
}

static int telit_le910c1tx_simdet_target(void *user_data)
{
	switch (telit_le910c1tx_sim_detect_get(user_data)) {
	case TELIT_LE910C1TX_SIM_DETECT_ACTIVE_LOW:
	case TELIT_LE910C1TX_SIM_DETECT_ACTIVE_HIGH:
		return TELIT_LE910C1TX_SIMDET_SIMIN_PIN;
	case TELIT_LE910C1TX_SIM_DETECT_FORCE_PRESENT:
		return TELIT_LE910C1TX_SIMDET_FORCE_PRESENT;
	default:
		return -1;
	}
}

static bool telit_le910c1tx_simdet_required(void *user_data)
{
	struct modem_cellular_data *data = (struct modem_cellular_data *)user_data;
	struct telit_le910c1tx_data *vendor_data =
		CONTAINER_OF(data, struct telit_le910c1tx_data, data);
	int target = telit_le910c1tx_simdet_target(user_data);

	/* AT#SIMDET should only be sent if the mode is not already correct */
	return (target >= 0) && (vendor_data->simdet_mode != target);
}

static bool telit_le910c1tx_simdet_pin_required(void *user_data)
{
	return (telit_le910c1tx_simdet_target(user_data) == TELIT_LE910C1TX_SIMDET_SIMIN_PIN) &&
	       telit_le910c1tx_simdet_required(user_data);
}

static bool telit_le910c1tx_simdet_force_present_required(void *user_data)
{
	return (telit_le910c1tx_simdet_target(user_data) == TELIT_LE910C1TX_SIMDET_FORCE_PRESENT) &&
	       telit_le910c1tx_simdet_required(user_data);
}

static const struct modem_cellular_vendor_config_common telit_le910c1tx_vendor = {
	/* clang-format off */
	.scripts = {
		.init = &telit_le910c1tx_init_chat_script,
		.network = &telit_le910c1tx_network_chat_script,
		.dial = &telit_le910c1tx_dial_chat_script,
		.periodic = &telit_le910c1tx_periodic_chat_script,
	},
	.unsol_matches = {
		.matches = telit_le910c1tx_unsol,
		.size = ARRAY_SIZE(telit_le910c1tx_unsol),
	},
	/* clang-format on */
	.chat_delimiter = "\r",
	.chat_filter = "\n",
	.baudrate_update_delay_ms = 300,
	.reset_power_on_delay_ms = 500,
	.power_pulse_duration_ms = 1500,
	.shutdown_power_pulse_duration_ms = 2750,
	.reset_pulse_duration_ms = 250,
	.startup_time_ms = 30000,
	.shutdown_time_ms = 25000,
};

#define MODEM_CELLULAR_DEVICE_TELIT_LE910C1TX(inst)                                                \
	MODEM_DT_INST_PPP_DEFINE(inst, MODEM_CELLULAR_INST_NAME(ppp, inst), NULL, 1500, 64);       \
                                                                                                   \
	static const struct telit_le910c1tx_config MODEM_CELLULAR_INST_NAME(vendor_inst, inst) = { \
		.bus_has_hwfc = DT_PROP(DT_INST_BUS(inst), hw_flow_control),                       \
		.sim_detect = DT_INST_ENUM_IDX_OR(inst, sim_detect,                                \
						  TELIT_LE910C1TX_SIM_DETECT_UNCHANGED),           \
	};                                                                                         \
                                                                                                   \
	static const struct modem_cellular_vendor_config MODEM_CELLULAR_INST_NAME(vendor_config,   \
										  inst) = {        \
		.common = &telit_le910c1tx_vendor,                                                 \
		.vendor_inst = &MODEM_CELLULAR_INST_NAME(vendor_inst, inst),                       \
	};                                                                                         \
                                                                                                   \
	static struct telit_le910c1tx_data MODEM_CELLULAR_INST_NAME(data, inst);                   \
                                                                                                   \
	MODEM_CELLULAR_DEFINE_AND_INIT_USER_PIPES(inst, (user_pipe_0, 3))                          \
                                                                                                   \
	MODEM_CELLULAR_DEFINE_INSTANCE(inst, &MODEM_CELLULAR_INST_NAME(vendor_config, inst))

DT_INST_FOREACH_STATUS_OKAY(MODEM_CELLULAR_DEVICE_TELIT_LE910C1TX)
