/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef VENDOR_PROTOCOL_H_
#define VENDOR_PROTOCOL_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Command IDs sent from host to device via Bulk OUT or Interrupt OUT */
enum vendor_command_id {
	VENDOR_CMD_GET_DEVICE_INFO = 0x01,
	VENDOR_CMD_START_MEASUREMENT = 0x02,
	VENDOR_CMD_READ_DATA = 0x03,
};

/* Event IDs sent from device to host via Interrupt IN */
enum vendor_event_id {
	VENDOR_EVENT_DATA_READY = 0x01,
};

/* Status codes carried in vendor_response.status */
enum vendor_status {
	VENDOR_STATUS_OK = 0x00,
	VENDOR_STATUS_INVALID_COMMAND = 0x01,
	VENDOR_STATUS_NOT_READY = 0x02,
};

/*
 * Fixed-size packed protocol structures.
 * No flexible-array members are used so that sizeof() is always well-defined.
 */

/* Host -> Device command header (Bulk OUT or Interrupt OUT) */
struct vendor_command {
	uint8_t id;
	uint8_t payload_length;
} __packed;

/* Device capabilities reported inside vendor_response.payload */
struct vendor_device_info {
	uint8_t protocol_major;
	uint8_t protocol_minor;
	uint8_t sensor_count;
	uint8_t capabilities;
} __packed;

/* Device -> Host response (Bulk IN); payload[60] carries optional data */
struct vendor_response {
	uint8_t command_id;
	uint8_t status;
	uint8_t payload_length;
	uint8_t reserved;
	uint8_t payload[60];
} __packed;

/* Device -> Host asynchronous event (Interrupt IN) */
struct vendor_event {
	uint8_t id;
	uint8_t status;
	uint16_t sequence;
} __packed;

/* Sensor measurement returned inside vendor_response.payload for READ_DATA */
struct vendor_sensor_data {
	int16_t temperature_centi_c;
	uint16_t humidity_centi_percent;
	uint32_t sample_counter;
} __packed;

#ifdef __cplusplus
}
#endif

#endif /* VENDOR_PROTOCOL_H_ */
