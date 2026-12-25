/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * One end of a radio link between two native_sim processes: sends the packet given on the
 * command line, or without one shows the first packet it receives on the console.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <cmdline.h>
#include <posix_native_task.h>

#define FREQ_HZ    868100000U
#define PACKET_MAX UINT8_MAX

struct received_packet {
	struct k_sem done;
	uint8_t data[PACKET_MAX];
	size_t len;
};

static bool use_gfsk;
static char *packet_hex;

static int configure(const struct device *dev, bool tx)
{
	const struct lora_modem_config_gfsk gfsk = {
		.frequency = FREQ_HZ,
		.bitrate = 50000U,
		.freq_deviation = 25000U,
		.bandwidth = 100000U,
		.pulse_shape = LORA_GFSK_PULSE_SHAPE_BT_0_5,
		.sync_word = {0xE6U, 0xD0U, 0x2BU},
		.sync_word_len = 3U,
		.preamble_len = 4U,
		.tx_power = 14,
		.tx = tx,
	};
	const struct lora_modem_config lora = {
		.frequency = FREQ_HZ,
		.bandwidth = BW_125_KHZ,
		.datarate = SF_7,
		.coding_rate = CR_4_5,
		.preamble_len = 8U,
		.tx_power = 14,
		.tx = tx,
	};

	return use_gfsk ? lora_config_gfsk(dev, &gfsk) : lora_config(dev, &lora);
}

static void send_packet(const struct device *dev)
{
	uint8_t data[PACKET_MAX];
	size_t len = hex2bin(packet_hex, strlen(packet_hex), data, sizeof(data));
	int ret;

	ret = lora_send(dev, data, len);
	if (ret < 0) {
		printk("Sending failed: %d\n", ret);
		return;
	}

	printk("Sent %zu bytes\n", len);
}

static void receive_cb(const struct device *dev, uint8_t *data, uint16_t size, int16_t rssi,
		       int8_t snr, void *user_data)
{
	struct received_packet *packet = user_data;

	ARG_UNUSED(rssi);
	ARG_UNUSED(snr);

	(void)lora_recv_async(dev, NULL, NULL);

	packet->len = MIN(size, sizeof(packet->data));
	memcpy(packet->data, data, packet->len);
	k_sem_give(&packet->done);
}

static void receive_packet(const struct device *dev)
{
	static struct received_packet packet;
	static char hex[2U * PACKET_MAX + 1U];
	int ret;

	k_sem_init(&packet.done, 0, 1);

	ret = lora_recv_async(dev, receive_cb, &packet);
	if (ret < 0) {
		printk("Receiving failed: %d\n", ret);
		return;
	}

	/* The radio is in receive mode: the other end can send */
	printk("Listening\n");

	(void)k_sem_take(&packet.done, K_FOREVER);
	(void)bin2hex(packet.data, packet.len, hex, sizeof(hex));
	printk("Received: %s\n", hex);
}

int main(void)
{
	const struct device *const dev = DEVICE_DT_GET(DT_ALIAS(lora0));
	int ret;

	if (!device_is_ready(dev)) {
		printk("%s is not ready\n", dev->name);
		return 0;
	}

	ret = configure(dev, packet_hex != NULL);
	if (ret < 0) {
		printk("Configuration failed: %d\n", ret);
		return 0;
	}

	if (packet_hex != NULL) {
		send_packet(dev);
	} else {
		receive_packet(dev);
	}

	return 0;
}

static void add_options(void)
{
	static struct args_struct_t options[] = {
		{
			.is_switch = true,
			.option = "gfsk",
			.type = 'b',
			.dest = &use_gfsk,
			.descript = "Use the GFSK modem instead of the LoRa modem",
		},
		{
			.option = "send",
			.name = "hex",
			.type = 's',
			.dest = &packet_hex,
			.descript = "Send this packet instead of receiving one",
		},
		ARG_TABLE_ENDMARKER,
	};

	native_add_command_line_opts(options);
}

NATIVE_TASK(add_options, PRE_BOOT_1, 10);
