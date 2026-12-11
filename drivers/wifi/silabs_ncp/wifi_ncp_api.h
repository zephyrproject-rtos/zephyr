/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Frames of the network processor, as the driver understands them.
 *
 * The network processor keeps its frames binary compatible from one release
 * to the next, not the headers that describe them: the driver carries its own
 * definitions, with the layout of every frame spelled out. The reference is
 * sli_connectivity_firmware.h of the connectivity firmware. Only the power
 * save is described here yet, the other frames still come from sli_nwp.h.
 *
 * The fields are little-endian. The processor does not pack its structures,
 * their padding appears here as reserved fields.
 */

#ifndef ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_API_H_
#define ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_API_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

/* Power save of the station. One command, the sub-command in the payload,
 * which starts with wifi_ncp_ps_hdr in both directions. The confirmation
 * echoes the sub-command and carries the matching response, or the header
 * alone when there is none. Get state and get profile are sent as the header
 * alone.
 */
#define WIFI_NCP_CMD_POWER_SAVE 0x79

enum wifi_ncp_ps_subcmd {
	WIFI_NCP_PS_SET_STATE = 1,
	WIFI_NCP_PS_GET_STATE = 2,
	WIFI_NCP_PS_SET_PROFILE = 3,
	WIFI_NCP_PS_CONFIGURE_PROFILE = 4,
	WIFI_NCP_PS_GET_PROFILE = 5,
};

/* Statuses of the confirmation of a power save command */
#define WIFI_NCP_PS_STATUS_OK 0x0000
/* Value out of its range, or unknown sub-command */
#define WIFI_NCP_PS_STATUS_EINVAL 0xD101
/* A profile is already selected */
#define WIFI_NCP_PS_STATUS_ESTATE 0xD102
/* The MAC could not queue the request, which had no effect */
#define WIFI_NCP_PS_STATUS_EBUSY 0xD105
/* The interface is not a station */
#define WIFI_NCP_PS_STATUS_EUNSUP 0xD106
/* The sub-command needs a selected profile */
#define WIFI_NCP_PS_STATUS_NO_PROFILE 0xD107
/* The payload is shorter than the sub-command expects */
#define WIFI_NCP_PS_STATUS_LENGTH_MISMATCH 0xD108
/* Unsupported size or version of the profile settings */
#define WIFI_NCP_PS_STATUS_NOT_SUPPORTED 0xD109

/* Listen interval of the listen interval wakeup mode, in time units
 * (1 TU = 1024 us). Not checked in the DTIM wakeup mode.
 */
#define WIFI_NCP_PS_LISTEN_INTERVAL_MIN_TU 100
#define WIFI_NCP_PS_LISTEN_INTERVAL_MAX_TU 1000

enum wifi_ncp_ps_state {
	WIFI_NCP_PS_OFF = 0,
	WIFI_NCP_PS_ON = 1,
};

/* Power save poll modes */
enum wifi_ncp_ps_psp_mode {
	WIFI_NCP_PS_PSP_MAX = 0,
	WIFI_NCP_PS_PSP_FAST = 1,
	WIFI_NCP_PS_PSP_ENHANCED_MAX = 2,
};

enum wifi_ncp_ps_wakeup_mode {
	/* Wake up at the DTIM beacons, the listen interval is ignored */
	WIFI_NCP_PS_WAKEUP_DTIM = 0,
	WIFI_NCP_PS_WAKEUP_LISTEN_INTERVAL = 1,
};

/* Identifiers of the profiles. The processor only checks the value: the
 * settings sent with the profile give it its meaning.
 */
enum wifi_ncp_ps_profile {
	WIFI_NCP_PS_PROFILE_HIGH_PERFORMANCE = 0,
	WIFI_NCP_PS_PROFILE_LOW_LATENCY = 1,
	WIFI_NCP_PS_PROFILE_BALANCED = 2,
	WIFI_NCP_PS_PROFILE_LOW_POWER = 3,
};

#define WIFI_NCP_PS_PROFILE_PARAMS_VERSION 0

struct wifi_ncp_ps_hdr {
	/* enum wifi_ncp_ps_subcmd */
	uint16_t subcmd;
	/* Reserved, zero */
	uint16_t ctrl;
} __packed;

/* Automatic TWT. The processor stores these settings and does not use them
 * yet.
 */
struct wifi_ncp_ps_auto_twt {
	uint16_t enable;
	uint16_t avg_tx_kbps;
	uint32_t tx_latency_ms;
	uint32_t rx_latency_ms;
} __packed;

/* Settings of a profile, sent with its selection and read back */
struct wifi_ncp_ps_profile_params {
	/* sizeof(struct wifi_ncp_ps_profile_params) */
	uint16_t size;
	/* WIFI_NCP_PS_PROFILE_PARAMS_VERSION */
	uint16_t version;
	/* enum wifi_ncp_ps_psp_mode */
	uint8_t psp_mode;
	/* enum wifi_ncp_ps_wakeup_mode */
	uint8_t wakeup_mode;
	/* WIFI_NCP_PS_LISTEN_INTERVAL_MIN_TU to WIFI_NCP_PS_LISTEN_INTERVAL_MAX_TU
	 * in the listen interval wakeup mode, ignored in the DTIM mode
	 */
	uint16_t listen_interval_tu;
	/* Time without traffic before going back to sleep */
	uint16_t idle_monitor_ms;
	/* Beacons missed in a row that are tolerated while asleep */
	uint8_t beacon_miss_ignore_limit;
	uint8_t reserved;
	struct wifi_ncp_ps_auto_twt auto_twt;
} __packed;

/* Settings a configure may change once a profile is selected. The automatic
 * TWT is ignored.
 */
struct wifi_ncp_ps_user_params {
	uint8_t wakeup_mode;
	uint8_t reserved1;
	uint16_t listen_interval_tu;
	uint8_t beacon_miss_ignore_limit;
	uint8_t reserved2[3];
	struct wifi_ncp_ps_auto_twt auto_twt;
} __packed;

struct wifi_ncp_ps_set_state_req {
	struct wifi_ncp_ps_hdr hdr;
	/* enum wifi_ncp_ps_state */
	uint32_t state;
} __packed;

struct wifi_ncp_ps_get_state_rsp {
	struct wifi_ncp_ps_hdr hdr;
	/* enum wifi_ncp_ps_state */
	uint32_t state;
} __packed;

struct wifi_ncp_ps_set_profile_req {
	struct wifi_ncp_ps_hdr hdr;
	/* enum wifi_ncp_ps_profile */
	uint32_t profile;
	struct wifi_ncp_ps_profile_params params;
} __packed;

struct wifi_ncp_ps_configure_req {
	struct wifi_ncp_ps_hdr hdr;
	struct wifi_ncp_ps_user_params params;
} __packed;

struct wifi_ncp_ps_get_profile_rsp {
	struct wifi_ncp_ps_hdr hdr;
	/* enum wifi_ncp_ps_profile */
	uint32_t profile;
	struct wifi_ncp_ps_profile_params params;
} __packed;

/* Layout of the processor, checked with its own definitions */
BUILD_ASSERT(sizeof(struct wifi_ncp_ps_hdr) == 4);
BUILD_ASSERT(sizeof(struct wifi_ncp_ps_auto_twt) == 12);
BUILD_ASSERT(sizeof(struct wifi_ncp_ps_profile_params) == 24);
BUILD_ASSERT(offsetof(struct wifi_ncp_ps_profile_params, beacon_miss_ignore_limit) == 10);
BUILD_ASSERT(offsetof(struct wifi_ncp_ps_profile_params, auto_twt) == 12);
BUILD_ASSERT(sizeof(struct wifi_ncp_ps_user_params) == 20);
BUILD_ASSERT(offsetof(struct wifi_ncp_ps_user_params, listen_interval_tu) == 2);
BUILD_ASSERT(offsetof(struct wifi_ncp_ps_user_params, beacon_miss_ignore_limit) == 4);
BUILD_ASSERT(offsetof(struct wifi_ncp_ps_user_params, auto_twt) == 8);
BUILD_ASSERT(sizeof(struct wifi_ncp_ps_set_state_req) == 8);
BUILD_ASSERT(sizeof(struct wifi_ncp_ps_get_state_rsp) == 8);
BUILD_ASSERT(sizeof(struct wifi_ncp_ps_set_profile_req) == 32);
BUILD_ASSERT(offsetof(struct wifi_ncp_ps_set_profile_req, params) == 8);
BUILD_ASSERT(sizeof(struct wifi_ncp_ps_configure_req) == 24);
BUILD_ASSERT(offsetof(struct wifi_ncp_ps_configure_req, params) == 4);
BUILD_ASSERT(sizeof(struct wifi_ncp_ps_get_profile_rsp) == 32);
BUILD_ASSERT(offsetof(struct wifi_ncp_ps_get_profile_rsp, params) == 8);

#endif /* ZEPHYR_DRIVERS_WIFI_SILABS_NCP_WIFI_NCP_API_H_ */
