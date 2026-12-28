/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Air medium connecting the SX127x or SX126x emulators of several native_sim processes. Every
 * process owns UDP port base + id on the loopback interface; each chunk of FSK bytes and each
 * LoRa packet put on air is sent to all other nodes, which play it on their emulator.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/arch/posix/posix_trace.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <cmdline.h>
#include <posix_native_task.h>

#include "sx127x_air_native_bottom.h"

#ifdef CONFIG_LORA_SX127X_EMUL_AIR_NATIVE
#include <zephyr/drivers/lora/sx127x_emul.h>

#define AIR_RADIO_COMPAT         semtech_sx1276
#define AIR_LOG_LEVEL            CONFIG_LORA_SX127X_EMUL_LOG_LEVEL
#define air_radio_set_tx_cb      sx127x_emul_set_tx_callback
#define air_radio_receive        sx127x_emul_air_receive
#define air_radio_set_lora_tx_cb sx127x_emul_set_lora_tx_callback
#define air_radio_receive_lora   sx127x_emul_air_receive_lora
#else
#include <zephyr/drivers/lora/sx126x_emul.h>

#define AIR_RADIO_COMPAT         semtech_sx1262
#define AIR_LOG_LEVEL            CONFIG_LORA_SX126X_EMUL_LOG_LEVEL
#define air_radio_set_tx_cb      sx126x_emul_set_tx_callback
#define air_radio_receive        sx126x_emul_air_receive
#define air_radio_set_lora_tx_cb sx126x_emul_set_lora_tx_callback
#define air_radio_receive_lora   sx126x_emul_air_receive_lora
#endif

LOG_MODULE_REGISTER(sx127x_air_native, AIR_LOG_LEVEL);

#define AIR_DEFAULT_ID       0U
#define AIR_DEFAULT_NODES    1U
#define AIR_DEFAULT_PORT     47000U
#define AIR_DEFAULT_RSSI_DBM (-60)

#define AIR_MAGIC           0x53583237U
#define AIR_VERSION         1U
#define AIR_FLAG_END        BIT(0)
#define AIR_HEADER_SIZE     24U
#define AIR_MAX_DATA        256U
#define AIR_POLL_PERIOD     K_MSEC(1)
#define AIR_MAX_RX_PER_POLL 16U

#define AIR_MODULATION_FSK  0U
#define AIR_MODULATION_LORA 1U

#define AIR_LORA_PARAMS_SIZE   12U
#define AIR_LORA_MAX_LEN       255U
#define AIR_LORA_REASSEMBLY    4U
#define AIR_LORA_FLAG_IMPLICIT BIT(0)
#define AIR_LORA_FLAG_CRC      BIT(1)
#define AIR_LORA_FLAG_IQ       BIT(2)
#define AIR_LORA_FLAG_LDRO     BIT(3)

/*
 * Datagram header, little endian:
 *  0 magic, u32
 *  4 version, u8
 *  5 source node id, u8
 *  6 flags (AIR_FLAG_END), u8
 *  7 modulation, u8: AIR_MODULATION_FSK or AIR_MODULATION_LORA
 *  8 transmission id, u32
 * 12 frequency in Hz, u32
 * 16 bit rate in bit/s, u32; 0 for LoRa
 * 20 RSSI at the receivers in dBm, s16
 * 22 data length, u16
 *
 * FSK data is the raw byte stream, split in any number of datagrams; the last datagram of a
 * transmission has AIR_FLAG_END set.
 *
 * LoRa data is a whole packet: the modulation parameters followed by the payload, split in
 * two datagrams of the same transmission id when it does not fit in one, the last with
 * AIR_FLAG_END set. Parameters, little endian:
 *  0 bandwidth in Hz, u32
 *  4 preamble length in symbols, u16
 *  6 spreading factor, u8
 *  7 coding rate, u8
 *  8 sync word, u8
 *  9 flags, u8 (AIR_LORA_FLAG_*)
 * 10 reserved, u16
 *
 * Builds whose receiver predates LoRa support ignore LoRa datagrams: they hand the bit rate
 * of 0 to sx127x_emul_air_receive(), which refuses it, and never exceed their buffer of
 * AIR_HEADER_SIZE + AIR_MAX_DATA bytes.
 */

struct air_lora_reassembly {
	bool used;
	uint8_t source;
	uint32_t tx_id;
	uint16_t len;
	uint8_t data[AIR_LORA_PARAMS_SIZE + AIR_LORA_MAX_LEN];
};

static uint32_t air_id = UINT32_MAX;
static uint32_t air_nodes = UINT32_MAX;
static uint32_t air_port = UINT32_MAX;
static int32_t air_rssi = INT32_MAX;

static uint32_t air_tx_id;

static const struct emul *const air_emul =
	EMUL_DT_GET(DT_COMPAT_GET_ANY_STATUS_OKAY(AIR_RADIO_COMPAT));

static void air_send(uint8_t modulation, uint32_t freq_hz, uint32_t bitrate, const uint8_t *data,
		     size_t len, bool end)
{
	uint8_t buf[AIR_HEADER_SIZE + AIR_MAX_DATA];

	sys_put_le32(AIR_MAGIC, &buf[0]);
	buf[4] = AIR_VERSION;
	buf[5] = (uint8_t)air_id;
	buf[6] = end ? AIR_FLAG_END : 0U;
	buf[7] = modulation;
	sys_put_le32(air_tx_id, &buf[8]);
	sys_put_le32(freq_hz, &buf[12]);
	sys_put_le32(bitrate, &buf[16]);
	sys_put_le16((uint16_t)(int16_t)air_rssi, &buf[20]);
	sys_put_le16((uint16_t)len, &buf[22]);
	memcpy(&buf[AIR_HEADER_SIZE], data, len);

	sx127x_air_bottom_send(buf, AIR_HEADER_SIZE + len);
}

static void air_tx_cb(const struct emul *target, uint32_t freq_hz, uint32_t bitrate,
		      const uint8_t *data, size_t len, bool end, void *user_data)
{
	ARG_UNUSED(target);
	ARG_UNUSED(user_data);

	do {
		size_t part = MIN(len, AIR_MAX_DATA);

		air_send(AIR_MODULATION_FSK, freq_hz, bitrate, data, part, end && part == len);
		data += part;
		len -= part;
	} while (len != 0U);

	if (end) {
		air_tx_id++;
	}
}

static void air_lora_tx_cb(const struct emul *target, uint32_t freq_hz,
			   const struct sx127x_emul_lora_params *params, const uint8_t *data,
			   size_t len, void *user_data)
{
	uint8_t buf[AIR_LORA_PARAMS_SIZE + AIR_LORA_MAX_LEN];
	size_t total = AIR_LORA_PARAMS_SIZE + MIN(len, AIR_LORA_MAX_LEN);
	size_t first = MIN(total, AIR_MAX_DATA);
	uint8_t flags = 0U;

	ARG_UNUSED(target);
	ARG_UNUSED(user_data);

	flags |= params->implicit_header ? AIR_LORA_FLAG_IMPLICIT : 0U;
	flags |= params->crc ? AIR_LORA_FLAG_CRC : 0U;
	flags |= params->iq_inverted ? AIR_LORA_FLAG_IQ : 0U;
	flags |= params->low_data_rate_optimize ? AIR_LORA_FLAG_LDRO : 0U;

	sys_put_le32(params->bandwidth_hz, &buf[0]);
	sys_put_le16(params->preamble_len, &buf[4]);
	buf[6] = params->spreading_factor;
	buf[7] = params->coding_rate;
	buf[8] = params->sync_word;
	buf[9] = flags;
	sys_put_le16(0U, &buf[10]);
	memcpy(&buf[AIR_LORA_PARAMS_SIZE], data, total - AIR_LORA_PARAMS_SIZE);

	air_send(AIR_MODULATION_LORA, freq_hz, 0U, buf, first, first == total);
	if (first < total) {
		air_send(AIR_MODULATION_LORA, freq_hz, 0U, &buf[first], total - first, true);
	}

	air_tx_id++;
}

static void air_lora_deliver(uint8_t source, uint32_t freq_hz, int16_t rssi, const uint8_t *buf,
			     size_t len)
{
	struct sx127x_emul_lora_params params;

	if (len < AIR_LORA_PARAMS_SIZE) {
		LOG_WRN("Ignoring malformed LoRa packet (%zu bytes)", len);
		return;
	}

	params.bandwidth_hz = sys_get_le32(&buf[0]);
	params.preamble_len = sys_get_le16(&buf[4]);
	params.spreading_factor = buf[6];
	params.coding_rate = buf[7];
	params.sync_word = buf[8];
	params.implicit_header = (buf[9] & AIR_LORA_FLAG_IMPLICIT) != 0U;
	params.crc = (buf[9] & AIR_LORA_FLAG_CRC) != 0U;
	params.iq_inverted = (buf[9] & AIR_LORA_FLAG_IQ) != 0U;
	params.low_data_rate_optimize = (buf[9] & AIR_LORA_FLAG_LDRO) != 0U;

	(void)air_radio_receive_lora(air_emul, source, freq_hz, &params, &buf[AIR_LORA_PARAMS_SIZE],
				     len - AIR_LORA_PARAMS_SIZE, rssi);
}

/* Collect the datagrams of a LoRa packet and play it once complete */
static void air_lora_receive(const uint8_t *hdr, const uint8_t *data, uint16_t len)
{
	static struct air_lora_reassembly pending[AIR_LORA_REASSEMBLY];
	struct air_lora_reassembly *r = NULL;
	uint8_t source = hdr[5];
	uint32_t tx_id = sys_get_le32(&hdr[8]);
	uint32_t freq_hz = sys_get_le32(&hdr[12]);
	int16_t rssi = (int16_t)sys_get_le16(&hdr[20]);
	bool end = (hdr[6] & AIR_FLAG_END) != 0U;

	ARRAY_FOR_EACH_PTR(pending, p) {
		if (p->used && p->source == source) {
			r = p;
			break;
		}
	}

	if (r != NULL && r->tx_id != tx_id) {
		/* The end of an earlier packet of this node was lost */
		r->used = false;
		r = NULL;
	}

	if (r == NULL && end) {
		air_lora_deliver(source, freq_hz, rssi, data, len);
		return;
	}

	if (r == NULL) {
		ARRAY_FOR_EACH_PTR(pending, p) {
			if (!p->used) {
				r = p;
				break;
			}
		}

		if (r == NULL) {
			LOG_WRN("Ignoring LoRa packet of node %u: too many in progress", source);
			return;
		}

		r->used = true;
		r->source = source;
		r->tx_id = tx_id;
		r->len = 0U;
	}

	if (len > sizeof(r->data) - r->len) {
		LOG_WRN("Ignoring malformed LoRa packet of node %u", source);
		r->used = false;
		return;
	}

	memcpy(&r->data[r->len], data, len);
	r->len += len;
	if (end) {
		r->used = false;
		air_lora_deliver(source, freq_hz, rssi, r->data, r->len);
	}
}

static void air_poll(struct k_timer *timer)
{
	uint8_t buf[AIR_HEADER_SIZE + AIR_MAX_DATA];

	ARG_UNUSED(timer);

	for (uint32_t i = 0U; i < AIR_MAX_RX_PER_POLL; i++) {
		size_t size = sx127x_air_bottom_recv(buf, sizeof(buf));
		uint16_t len;

		if (size == 0U) {
			break;
		}

		if (size < AIR_HEADER_SIZE) {
			LOG_WRN("Ignoring malformed datagram (%zu bytes)", size);
			continue;
		}

		len = sys_get_le16(&buf[22]);
		if (sys_get_le32(&buf[0]) != AIR_MAGIC || buf[4] != AIR_VERSION ||
		    size != AIR_HEADER_SIZE + len) {
			LOG_WRN("Ignoring malformed datagram (%zu bytes)", size);
			continue;
		}

		if (buf[5] == air_id || len == 0U) {
			continue;
		}

		switch (buf[7]) {
		case AIR_MODULATION_FSK:
			(void)air_radio_receive(air_emul, buf[5], sys_get_le32(&buf[12]),
						sys_get_le32(&buf[16]), &buf[AIR_HEADER_SIZE], len,
						(int16_t)sys_get_le16(&buf[20]));
			break;
		case AIR_MODULATION_LORA:
			air_lora_receive(buf, &buf[AIR_HEADER_SIZE], len);
			break;
		default:
			/* Modulation of a newer build */
			break;
		}
	}
}

static int sx127x_air_native_init(void)
{
	static struct k_timer poll_timer;

	if (air_nodes <= 1U) {
		LOG_DBG("Single node, air medium disabled");
		return 0;
	}

	sx127x_air_bottom_open(air_id, air_nodes, air_port);
	air_radio_set_tx_cb(air_emul, air_tx_cb, NULL);
	air_radio_set_lora_tx_cb(air_emul, air_lora_tx_cb, NULL);
#ifdef CONFIG_LORA_SX126X_EMUL_AIR_NATIVE
	/* The host can hold up a datagram for longer than a carrier lasts without new bytes */
	sx126x_emul_set_idle_noise(air_emul, false);
#endif
	k_timer_init(&poll_timer, air_poll, NULL);
	k_timer_start(&poll_timer, AIR_POLL_PERIOD, AIR_POLL_PERIOD);
	LOG_INF("Node %u of %u on UDP port %u, RSSI %d dBm", air_id, air_nodes, air_port + air_id,
		air_rssi);

	return 0;
}

SYS_INIT(sx127x_air_native_init, POST_KERNEL, 99);

static void sx127x_air_native_options_defaults(void)
{
	if (air_id == UINT32_MAX) {
		air_id = AIR_DEFAULT_ID;
	}

	if (air_nodes == UINT32_MAX) {
		air_nodes = AIR_DEFAULT_NODES;
	}

	if (air_port == UINT32_MAX) {
		air_port = AIR_DEFAULT_PORT;
	}

	if (air_rssi == INT32_MAX) {
		air_rssi = AIR_DEFAULT_RSSI_DBM;
	}

	air_rssi = CLAMP(air_rssi, INT16_MIN, INT16_MAX);

	if (air_nodes <= 1U) {
		return;
	}

	if (air_nodes > UINT8_MAX + 1U) {
		posix_print_error_and_exit("sx127x air: at most %u nodes are supported\n",
					   UINT8_MAX + 1U);
	}

	if (air_id >= air_nodes) {
		posix_print_error_and_exit("sx127x air: node id %u out of range for %u nodes\n",
					   air_id, air_nodes);
	}

	if (air_port == 0U || air_port > UINT16_MAX || air_nodes > UINT16_MAX + 1U - air_port) {
		posix_print_error_and_exit("sx127x air: UDP port %u out of range for %u nodes\n",
					   air_port, air_nodes);
	}
}

static void sx127x_air_native_options(void)
{
	static struct args_struct_t options[] = {
		{
			.option = "sx127x-air-id",
			.name = "id",
			.type = 'u',
			.dest = &air_id,
			.descript = "Node id of this process on the radio emulator air medium "
				    "(default 0)",
		},
		{
			.option = "sx127x-air-nodes",
			.name = "count",
			.type = 'u',
			.dest = &air_nodes,
			.descript = "Number of processes sharing the radio emulator air medium; "
				    "1 disables it (default 1)",
		},
		{
			.option = "sx127x-air-port",
			.name = "port",
			.type = 'u',
			.dest = &air_port,
			.descript = "UDP port of node 0 on the loopback interface, node n uses "
				    "port + n (default 47000)",
		},
		{
			.option = "sx127x-air-rssi",
			.name = "dBm",
			.type = 'i',
			.dest = &air_rssi,
			.descript = "RSSI reported to the other nodes for the transmissions of "
				    "this node (default -60)",
		},
		ARG_TABLE_ENDMARKER,
	};

	native_add_command_line_opts(options);
}

NATIVE_TASK(sx127x_air_native_options, PRE_BOOT_1, 10);
NATIVE_TASK(sx127x_air_native_options_defaults, PRE_BOOT_2, 10);
