/*
 * Copyright 2024-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/arch/cpu.h>

#include <zephyr/init.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#include <zephyr/drivers/bluetooth.h>
#include <zephyr/drivers/bluetooth/h4.h>
#include <zephyr/bluetooth/hci_types.h>

#define LOG_LEVEL CONFIG_BT_HCI_DRIVER_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_nxp_ctlr);

#include "common/bt_str.h"
#include "bt_nxp_shell.h"

#define DT_DRV_COMPAT nxp_bt_hci_uart

#define FW_UPLOAD_CHANGE_TIMEOUT_RETRY_COUNT            6
#define HCI_CMD_STORE_BT_CAL_DATA_ANNEX100_OCF          0xFF
#define HCI_CMD_STORE_BT_CAL_DATA_PARAM_ANNEX100_LENGTH 16
#define HCI_CMD_STORE_BT_CAL_DATA_OCF                   0x61
#define HCI_CMD_STORE_BT_CAL_DATA_PARAM_LENGTH          32
#define HCI_CMD_BT_CONFIG_IR_OCF                        0x0D
#define HCI_CMD_BT_CONFIG_IR_LENGTH                     2
#define HCI_CMD_BT_CONFIG_IR_MODE                       0x02
#define HCI_CMD_BT_CONFIG_IR_PARAM                      0xFF
#define HCI_CMD_BT_CONFIG_IR_OPCODE                     BT_OP(BT_OGF_VS, HCI_CMD_BT_CONFIG_IR_OCF)
#define IR_TRIGGER_EVENT_SIZE                           7U
#define IR_TRIGGER_BYTE5_EXPECTED                       0xfcU
#define IR_TRIGGER_BYTE6_EXPECTED                       0x00U

extern const unsigned char *bt_fw_bin;
extern const unsigned int bt_fw_bin_len;

static const struct device *uart_dev = DEVICE_DT_GET(DT_INST_GPARENT(0));

#if !defined(CONFIG_HCI_NXP_SET_CAL_DATA)
#define bt_nxp_set_calibration_data_annex55(ls) 0
#endif

#if !defined(CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100)
#define bt_nxp_set_calibration_data_annex100(ls) 0
#endif

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), sdio_reset_gpios)
struct gpio_dt_spec sdio_reset = GPIO_DT_SPEC_GET(DT_DRV_INST(0), sdio_reset_gpios);
#endif /* DT_NODE_HAS_PROP(DT_DRV_INST(0), sdio_reset_gpios) */
#if DT_NODE_HAS_PROP(DT_DRV_INST(0), w_disable_gpios)
struct gpio_dt_spec w_disable = GPIO_DT_SPEC_GET(DT_DRV_INST(0), w_disable_gpios);
#endif /* DT_NODE_HAS_PROP(DT_DRV_INST(0), w_disable_gpios) */

struct nxp_ctlr_dev_data {
	uint32_t primary_speed;
	bool primary_flowcontrol;
	uint32_t secondary_speed;
	bool secondary_flowcontrol;
};

static struct nxp_ctlr_dev_data uart_dev_data;

#define DI         0x07U
#define POLYNOMIAL 0x04c11db7UL

#define CRC32_LEN 4

static unsigned long crc_table[256U];
static bool made_table;
#if (defined(CONFIG_BT_NXP_CTRL_WAKE_ON_BT) && defined(CONFIG_BT_NXP_CTRL_WAKE_ON_BT_LED_BLINK))
#define LED0_NODE DT_ALIAS(led0)

static const struct gpio_dt_spec led_gpio = GPIO_DT_SPEC_GET(LED0_NODE, gpios);
#define BLINK_ONOFF K_MSEC(1000)
static struct k_work_delayable led_blink_work;
static void led_blink_cb(struct k_work *work)
{
	int current_state = gpio_pin_get_dt(&led_gpio);

	if (current_state == 0) {
		/* LED is OFF, turn it ON briefly */
		gpio_pin_set_dt(&led_gpio, 1);
		k_work_reschedule(&led_blink_work, BLINK_ONOFF);
	} else {
		/* LED is ON, turn it OFF and keep it OFF */
		gpio_pin_set_dt(&led_gpio, 0);
		/* Don't reschedule - wait for next interrupt */
	}
}

#endif /* CONFIG_BT_NXP_CTRL_WAKE_ON_BT && CONFIG_BT_NXP_CTRL_WAKE_ON_BT_LED_BLINK */

#if defined(CONFIG_BT_NXP_CTRL_WAKE_ON_BT)
static struct gpio_callback bt_wakeup_callback;
static void gpio_wakeup_callback_bt(const struct device *port, struct gpio_callback *cb,
				 gpio_port_pins_t pins)
{
#if (defined(CONFIG_BT_NXP_CTRL_WAKE_ON_BT_LED_BLINK))
	/* Schedule LED blink when activity is detected on wake-up IO */
	k_work_schedule(&led_blink_work, BLINK_ONOFF);
#endif
}
#endif

static void fw_upload_gen_crc32_table(void)
{
	int i, j;
	unsigned long crc_accum;

	if (made_table) {
		return;
	}

	for (i = 0; i < 256; i++) {
		crc_accum = ((unsigned long)i << 24);
		for (j = 0; j < 8; j++) {
			if (crc_accum & 0x80000000L) {
				crc_accum = (crc_accum << 1) ^ POLYNOMIAL;
			} else {
				crc_accum = (crc_accum << 1);
			}
		}
		crc_table[i] = crc_accum;
	}

	/* Mark CRC32 table generation complete */
	made_table = true;
}

static unsigned char fw_upload_crc8(unsigned char *array, unsigned char len)
{
	unsigned char crc_8 = 0xff;

	crc_8 = crc8(array, len, DI, crc_8, false);

	return crc_8;
}

static unsigned long fw_upload_update_crc32(unsigned long crc_accum, char *data_blk_ptr,
					 int data_blk_size)
{
	unsigned int i, j;

	for (j = 0; j < data_blk_size; j++) {
		i = ((unsigned int)(crc_accum >> 24) ^ *data_blk_ptr++) & 0xff;
		crc_accum = (crc_accum << 8) ^ crc_table[i];
	}
	return crc_accum;
}

#define CMD4 0x4U
#define CMD6 0x6U
#define CMD7 0x7U

#define V1_HEADER_DATA_REQ  0xa5U
#define V1_START_INDICATION 0xaaU
#define V1_REQUEST_ACK      0x5aU

#define V3_START_INDICATION 0xabU
#define V3_HEADER_DATA_REQ  0xa7U
#define V3_REQUEST_ACK      0x7aU
#define V3_TIMEOUT_ACK      0x7bU
#define V3_CRC_ERROR        0x7cU

#define REQ_HEADER_LEN    1U
#define A6REQ_PAYLOAD_LEN 8U
#define AbREQ_PAYLOAD_LEN 3U

#define CRC_ERR_BIT          BIT(0)
#define NAK_REC_BIT          BIT(1)
#define TIMEOUT_REC_ACK_BIT  BIT(2)
#define TIMEOUT_REC_HEAD_BIT BIT(3)
#define TIMEOUT_REC_DATA_BIT BIT(4)
#define INVALID_CMD_REC_BIT  BIT(5)
#define WIFI_MIC_FAIL_BIT    BIT(6)
#define BT_MIC_FAIL_BIT      BIT(7)

#define CMD_HDR_LEN 16

/* CMD5 Header to change bootloader baud rate */
static uint8_t cmd5_hdrData[CMD_HDR_LEN] = {0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
					    0x2c, 0x00, 0x00, 0x00, 0x77, 0xdb, 0xfd, 0xe0};
/* CMD7 Header to change timeout of bootloader */
static uint8_t cmd7_hdrData[CMD_HDR_LEN] = {0x07, 0x00, 0x00, 0x00, 0x70, 0x00, 0x00, 0x00,
					    0x00, 0x00, 0x00, 0x00, 0x5b, 0x88, 0xf8, 0xba};

enum bt_nxp_ctlr_version {
	VER1 = 1,
	VER2,
	VER3,
};

struct change_speed_config {
	uint32_t clk_div_addr;
	uint32_t clk_div_val;
	uint32_t uart_clk_div_addr;
	uint32_t uart_clk_div_val;
	uint32_t mcr_addr;
	uint32_t mcr_val;
	uint32_t reinit_addr;
	uint32_t reinit_val;
	uint32_t icr_addr;
	uint32_t icr_val;
	uint32_t fcr_addr;
	uint32_t fcr_val;
};

#define SEND_BUFFER_MAX_LENGTH  4096 /* The supported maximum FW chunk size is 4 KB */
#define RECV_RING_BUFFER_LENGTH 1024

struct nxp_ctlr_fw_upload_state {
	uint8_t version;
	uint8_t hdr_sig;

	uint8_t buffer[A6REQ_PAYLOAD_LEN + REQ_HEADER_LEN + 1];

	uint8_t send_buffer[SEND_BUFFER_MAX_LENGTH];

	struct {
		uint8_t buffer[RECV_RING_BUFFER_LENGTH];
		uint32_t head;
		uint32_t tail;
		struct k_sem sem;
	} rx;

	uint16_t length;
	uint32_t offset;
	uint16_t error;
	uint8_t crc8;

	uint32_t last_offset;
	uint8_t change_speed_buffer[sizeof(struct change_speed_config) + CRC32_LEN];

	uint32_t fw_length;
	uint32_t current_length;
	const uint8_t *fw;

	uint32_t cmd7_change_timeout_len;
	uint32_t change_speed_buffer_len;

	bool wait_hdr_sig;

	bool is_hdr_data;
	bool is_error_case;
	bool is_cmd7_req;
	bool is_entry_point_req;
	bool is_setup_done;
	bool is_ir_request;
	bool hci_opened;
	bool ir_ack_unknown;
	bool firmware_loaded;
	bool uart_finalization_pending;
	bool baudrate_updated;
	/* Nonzero only while receiving/downloading after an IR command. */
	int64_t recovery_deadline;

	uint8_t last_5bytes_buffer[6];
};

static struct nxp_ctlr_fw_upload_state fw_upload;

/* Serialize thread-context lifecycle operations, never the UART ISR. */
static K_MUTEX_DEFINE(ctlr_lock);
static uint32_t shell_ir_generation;

static bool fw_upload_recovery_expired(void)
{
	return fw_upload.recovery_deadline != 0 &&
	       k_uptime_get() >= fw_upload.recovery_deadline;
}

static int fw_upload_read_data_tmo(uint8_t *buffer, uint32_t len, uint32_t timeout_ms)
{
	int err;

	while (len > 0) {
		uint32_t wait_ms = timeout_ms;

		if (fw_upload.recovery_deadline != 0) {
			int64_t remaining = fw_upload.recovery_deadline - k_uptime_get();

			if (remaining <= 0) {
				return -ETIMEDOUT;
			}
			wait_ms = MIN((int64_t)wait_ms, remaining);
		}
		err = k_sem_take(&fw_upload.rx.sem, K_MSEC(wait_ms));
		if (fw_upload_recovery_expired()) {
			return -ETIMEDOUT;
		}
		if (err < 0) {
			return err;
		}
		*buffer = fw_upload.rx.buffer[fw_upload.rx.tail];
		buffer++;
		fw_upload.rx.tail++;
		fw_upload.rx.tail = fw_upload.rx.tail % sizeof(fw_upload.rx.buffer);
		len--;
	}
	return 0;
}

static int fw_upload_read_data(uint8_t *buffer, uint32_t len)
{
	return fw_upload_read_data_tmo(buffer, len,
					   CONFIG_BT_H4_NXP_CTLR_WAIT_HDR_SIG_TIMEOUT);
}

static void fw_upload_read_to_clear(void)
{
	uint32_t key;

	key = irq_lock();
	k_sem_reset(&fw_upload.rx.sem);
	fw_upload.rx.head = 0;
	fw_upload.rx.tail = 0;
	irq_unlock(key);
}

static int fw_upload_wait_for_hdr_sig(void)
{
	int err;
	int64_t end;
	uint8_t c;

	end = k_uptime_get() + CONFIG_BT_H4_NXP_CTLR_WAIT_HDR_SIG_TIMEOUT;
	fw_upload.hdr_sig = 0xFF;

	while (k_uptime_get() < end) {
		err = fw_upload_read_data(&c, 1);
		if (err == -ETIMEDOUT && fw_upload_recovery_expired()) {
			return err;
		}
		if (err < 0) {
			k_msleep(1);
			continue;
		}
		if ((c == V1_HEADER_DATA_REQ) || (c == V1_START_INDICATION) ||
		    (c == V3_START_INDICATION) || (c == V3_HEADER_DATA_REQ)) {
			LOG_DBG("HDR SIG found 0x%02X", c);
			fw_upload.hdr_sig = c;
			if (fw_upload.version == 0) {
				if ((c == V3_START_INDICATION) || (c == V3_HEADER_DATA_REQ)) {
					fw_upload.version = VER3;
				} else {
					fw_upload.version = VER1;
				}
			}
			return 0;
		}
	}
	LOG_ERR("HDR SIG not found");
	return fw_upload_recovery_expired() ? -ETIMEDOUT : -EIO;
}

static void fw_upload_write_data(const uint8_t *buffer, uint32_t len)
{
	for (int i = 0; i < len; i++) {
		uart_poll_out(uart_dev, buffer[i]);
	}
}

static int fw_upload_request_check_crc(uint8_t *buffer, uint8_t request)
{
	uint8_t crc;

	if (request == V3_HEADER_DATA_REQ) {
		crc = fw_upload_crc8(buffer, A6REQ_PAYLOAD_LEN + REQ_HEADER_LEN);
		if (crc != buffer[A6REQ_PAYLOAD_LEN + REQ_HEADER_LEN]) {
			LOG_ERR("Request %d, CRC check failed", request);
			return -EINVAL;
		}
	} else if (request == V3_START_INDICATION) {
		crc = fw_upload_crc8(buffer, AbREQ_PAYLOAD_LEN + REQ_HEADER_LEN);
		if (crc != buffer[AbREQ_PAYLOAD_LEN + REQ_HEADER_LEN]) {
			LOG_ERR("Request %d, CRC check failed", request);
			return -EINVAL;
		}
	} else {
		LOG_ERR("Invalid request %d", request);
	}

	return 0;
}

static void fw_upload_send_ack(uint8_t ack)
{
	if ((ack == V3_REQUEST_ACK) || (ack == V3_CRC_ERROR)) {
		/* prepare crc for 0x7A or 0x7C */
		fw_upload.buffer[0] = ack;
		fw_upload.buffer[1] = fw_upload_crc8(fw_upload.buffer, 1);
		fw_upload_write_data(fw_upload.buffer, 2);
		LOG_DBG("ACK = %x, CRC = %x", ack, fw_upload.buffer[1]);
	} else if (ack == V3_TIMEOUT_ACK) {
		/* prepare crc for 0x7B */
		fw_upload.buffer[0] = ack;
		sys_put_le32(fw_upload.offset, &fw_upload.buffer[1]);
		fw_upload.buffer[5] = fw_upload_crc8(fw_upload.buffer, 5);
		fw_upload_write_data(fw_upload.buffer, 6);
		LOG_DBG("ACK = %x, CRC = %x", ack, fw_upload.buffer[5]);
	} else {
		LOG_ERR("Invalid ack");
	}
}

static int fw_upload_wait_req(bool secondary_speed)
{
	int err;
	uint32_t len;
	uint8_t buffer[10];

	buffer[0] = fw_upload.hdr_sig;
	if (fw_upload.hdr_sig == V3_HEADER_DATA_REQ) {
		/* CMD LINE: 0xA7 <len><offset><error><CRC8> */
		len = A6REQ_PAYLOAD_LEN + 1;
	} else if (fw_upload.hdr_sig == V3_START_INDICATION) {
		/* CMD LINE: 0xAB <CHIP ID><SW loader REV 1 byte><CRC8> */
		len = AbREQ_PAYLOAD_LEN + 1;
	} else {
		return -EINVAL;
	}

	err = fw_upload_read_data(&buffer[1], len);
	if (err < 0) {
		LOG_ERR("Fail to read req");
		return err;
	}

	err = fw_upload_request_check_crc(buffer, fw_upload.hdr_sig);
	if (err != 0) {
		LOG_ERR("Fail to check CRC");
		fw_upload_send_ack(V3_CRC_ERROR);
		return err;
	}

	if (fw_upload.hdr_sig == V3_HEADER_DATA_REQ) {
		fw_upload.length = sys_get_le16(&buffer[1]);
		fw_upload.offset = sys_get_le32(&buffer[3]);
		fw_upload.error = sys_get_le16(&buffer[7]);
		fw_upload.crc8 = buffer[9];
		LOG_DBG("Req: %hhd, %hd, %d, %hd, %hhd", fw_upload.hdr_sig, fw_upload.length,
			fw_upload.offset, fw_upload.error, fw_upload.crc8);
	} else if (fw_upload.hdr_sig == V3_START_INDICATION) {
		uint16_t chip_id;

		fw_upload_send_ack(V3_REQUEST_ACK);
		chip_id = sys_get_le16(&buffer[1]);
		LOG_DBG("Indicate: %hhd, %hd, %hhd, %hhd", fw_upload.hdr_sig, chip_id, buffer[3],
			buffer[4]);

		if (!secondary_speed) {
			return -EINVAL;
		}
	}

	return 0;
}

static int fw_upload_change_timeout(void)
{
	int err = 0;
	bool first = true;
	uint8_t retry = FW_UPLOAD_CHANGE_TIMEOUT_RETRY_COUNT;

	LOG_DBG("");

	fw_upload_gen_crc32_table();

	while (true) {
		if (fw_upload_recovery_expired()) {
			return -ETIMEDOUT;
		}
		err = fw_upload_wait_for_hdr_sig();
		if (err == -ETIMEDOUT && fw_upload_recovery_expired()) {
			return err;
		}
		if (err) {
			continue;
		}

		if (fw_upload.version == VER1) {
			return 0;
		} else if (fw_upload.version == VER3) {
			err = fw_upload_wait_req(true);
			if (err) {
				continue;
			}

			if (fw_upload.length == 0) {
				continue;
			}

			if (fw_upload.error == 0) {
				if (first || (fw_upload.last_offset == fw_upload.offset)) {
					fw_upload_send_ack(V3_REQUEST_ACK);
					fw_upload_write_data(cmd7_hdrData,
							     fw_upload.length > CMD_HDR_LEN
								     ? CMD_HDR_LEN
								     : fw_upload.length);
					fw_upload.last_offset = fw_upload.offset;
					first = false;
				} else {
					fw_upload.cmd7_change_timeout_len = CMD_HDR_LEN;
					fw_upload.wait_hdr_sig = false;
					return 0;
				}
			} else {
				if (retry > 0) {
					retry--;
					fw_upload_send_ack(V3_TIMEOUT_ACK);
				} else {
					LOG_ERR("Fail to change timeout with response err %d",
						fw_upload.error);
					return -ENOTSUP;
				}
			}
		} else {
			LOG_ERR("Unsupported version %d", fw_upload.version);
			return -ENOTSUP;
		}
	}

	return -EINVAL;
}

typedef struct {
	uint32_t uartBaudRate;
	uint32_t uartDivisio;
	uint32_t uartClkDivisor;
} uart_baudrate_clkDiv_map_t;

static const uart_baudrate_clkDiv_map_t clk_div_map[] = {
	{115200U, 16U, 0x0075F6FDU},
	{1000000U, 2U, 0x00800000U},
	{3000000U, 1U, 0x00C00000U},
};

static int fw_upload_change_speed_config(struct change_speed_config *config, uint32_t speed)
{
	config->clk_div_addr = 0x7f00008fU;
	config->uart_clk_div_addr = 0x7f000090U;
	config->mcr_addr = 0x7f000091U;
	config->reinit_addr = 0x7f000092U;
	config->icr_addr = 0x7f000093U;
	config->fcr_addr = 0x7f000094U;

	config->mcr_val = 0x00000022U;
	config->reinit_val = 0x00000001U;
	config->icr_val = 0x000000c7U;
	config->fcr_val = 0x000000c7U;

	for (int i = 0; i < ARRAY_SIZE(clk_div_map); i++) {
		if (speed == clk_div_map[i].uartBaudRate) {
			config->clk_div_val = clk_div_map[i].uartClkDivisor;
			config->uart_clk_div_val = clk_div_map[i].uartDivisio;
			return 0;
		}
	}
	return -ENOTSUP;
}

static int fw_upload_wait_length(uint8_t flag)
{
	uint8_t buffer[4];
	uint16_t len;
	uint16_t len_comp;
	int err;
	uint8_t ack;

	err = fw_upload_read_data(buffer, sizeof(buffer));
	if (err < 0) {
		return err;
	}

	len = sys_get_le16(buffer);
	len_comp = sys_get_le16(&buffer[2]);

	if ((len ^ len_comp) == 0xFFFF) {
		LOG_DBG("remote asks for %d bytes", len);

		/* Successful. Send back the ack. */
		if ((fw_upload.hdr_sig == V1_HEADER_DATA_REQ) ||
		    (fw_upload.hdr_sig == V1_START_INDICATION)) {
			ack = V1_REQUEST_ACK;
			fw_upload_write_data(&ack, 1);
			if (fw_upload.hdr_sig == V1_START_INDICATION) {
				/* Eliminated longjmp(resync, 1); returning restart status */
				return (uint16_t)V1_START_INDICATION;
			}
		}
	} else {
		LOG_ERR("remote asks len %d bytes", len);
		LOG_ERR("remote asks len_comp %d bytes", len_comp);
		/* Failure due to mismatch. */
		ack = 0xbf;
		fw_upload_write_data(&ack, 1);
		/* An invalid request cannot prove completion of an IR download. */
		if (fw_upload.is_ir_request) {
			return -EINVAL;
		}
		/* Start all over again. */
		if (flag) {
			/* Eliminated longjmp(resync, 1); returning restart status */
			return (uint16_t)V1_START_INDICATION;
		}
		len = 0;
	}
	return len;
}

static uint32_t fw_upload_get_payload_length(uint8_t *cmd)
{
	uint32_t len;

	len = sys_get_le32(&cmd[8]);

	return len;
}

static int fw_upload_get_hdr_start(uint8_t *buffer)
{
	int err;
	bool done = false;
	uint32_t count = 0;

	while (!done) {
		err = fw_upload_read_data(&fw_upload.hdr_sig, 1);
		if (err >= 0) {
			if (fw_upload.hdr_sig == V1_HEADER_DATA_REQ) {
				buffer[count++] = fw_upload.hdr_sig;
				done = true;
				LOG_DBG("Found header %x", fw_upload.hdr_sig);
			}
		} else {
			LOG_ERR("Fail to read HDR sig %d", err);
			return err;
		}
	}
	err = fw_upload_read_data(&buffer[count], 4);
	if (err < 0) {
		LOG_ERR("Fail to read HDR payload %d", err);
	}
	return err;
}

static int fw_upload_len_valid(uint8_t *buffer, uint16_t *length)
{
	uint16_t len;
	uint16_t len_comp;

	len = sys_get_le16(&buffer[1]);
	len_comp = sys_get_le16(&buffer[3]);

	if ((len ^ len_comp) == 0xFFFFU) {
		*length = len;
		return 0;
	} else {
		return -EINVAL;
	}
}

static int fw_upload_get_last_5bytes(uint8_t *buffer)
{
	int err;
	uint32_t payload_len;
	uint16_t len = 0;

	memset(fw_upload.last_5bytes_buffer, 0, sizeof(fw_upload.last_5bytes_buffer));

	err = fw_upload_get_hdr_start(fw_upload.last_5bytes_buffer);
	if (err < 0) {
		return err;
	}
	err = fw_upload_len_valid(fw_upload.last_5bytes_buffer, &len);
	if (err >= 0) {
		LOG_DBG("Valid len %d", len);
	} else {
		LOG_ERR("Invalid HDR");
		return err;
	}

	payload_len = fw_upload_get_payload_length(buffer);

	if ((len == CMD_HDR_LEN) || ((uint32_t)len == payload_len)) {
		LOG_DBG("Len valid");
		fw_upload.is_error_case = false;
		return 0;
	}

	LOG_DBG("Len invalid");
	fw_upload.is_error_case = true;

	return -EINVAL;
}

static void fw_upload_update_result(uint32_t payload_len, uint16_t *sending_len,
				    bool *first_chunk_sent)
{
	if (fw_upload.is_cmd7_req || fw_upload.is_entry_point_req) {
		*sending_len = CMD_HDR_LEN;
		*first_chunk_sent = true;
	} else {
		*sending_len = payload_len;
		*first_chunk_sent = false;
		if (*sending_len == CMD_HDR_LEN) {
			fw_upload.is_hdr_data = true;
		}
	}
}

static int fw_upload_write_hdr_and_payload(uint16_t len_to_send, uint8_t *buffer, bool new_speed)
{
	int err;
	uint32_t payload_len;
	bool send_done = false;
	uint16_t sending_len = CMD_HDR_LEN;
	bool first_chunk_sent = false;

	LOG_DBG("");

	payload_len = fw_upload_get_payload_length(buffer);

	while (!send_done) {
		if (fw_upload_recovery_expired()) {
			return -ETIMEDOUT;
		}
		if (sending_len == len_to_send) {
			if ((sending_len == CMD_HDR_LEN) && (!fw_upload.is_hdr_data)) {
				if ((first_chunk_sent == false) ||
				    (first_chunk_sent && fw_upload.is_error_case)) {
					LOG_DBG("Send first chunk: len %d", sending_len);
					fw_upload_write_data(buffer, sending_len);
					fw_upload_update_result(payload_len, &sending_len,
								&first_chunk_sent);
				} else {
					send_done = true;
					break;
				}
			} else {
				LOG_DBG("Send data: len %d", sending_len);
				if (sending_len) {
					fw_upload_write_data(&buffer[CMD_HDR_LEN], sending_len);
					first_chunk_sent = true;
					sending_len = CMD_HDR_LEN;
					fw_upload.is_hdr_data = false;
					if (new_speed) {
						return 0;
					}
				} else {
					LOG_DBG("Download Complete");
					return 0;
				}
			}
		} else {
			if ((len_to_send & 0x01) == 0x01) {
				if (len_to_send == (CMD_HDR_LEN + 1)) {
					LOG_DBG("Resending first chunk...");
					fw_upload_write_data(buffer, len_to_send - 1);
					sending_len = payload_len;
					first_chunk_sent = false;
				} else if (len_to_send == (payload_len + 1)) {
					LOG_DBG("Resending second chunk...");
					fw_upload_write_data(&buffer[CMD_HDR_LEN], len_to_send - 1);
					sending_len = CMD_HDR_LEN;
					first_chunk_sent = true;
				}
			} else if (len_to_send == CMD_HDR_LEN) {
				LOG_DBG("Resending send buffer...");
				fw_upload_write_data(buffer, len_to_send);
				sending_len = payload_len;
				first_chunk_sent = false;
			} else if (len_to_send == payload_len) {
				LOG_DBG("Resending second chunk...");
				fw_upload_write_data(&buffer[CMD_HDR_LEN], len_to_send);
				sending_len = CMD_HDR_LEN;
				first_chunk_sent = true;
			}
		}

		err = fw_upload_get_last_5bytes(buffer);
		if (err < 0) {
			LOG_ERR("Fail to get response");
			return err;
		}

		if (fw_upload_len_valid(fw_upload.last_5bytes_buffer, &len_to_send) == 0) {
			uint8_t ack = V1_REQUEST_ACK;

			fw_upload_write_data(&ack, sizeof(ack));
			LOG_DBG("BOOT_HEADER_ACK 0x5a sent");
		}
	}
	return len_to_send;
}

static int fw_upload_uart_reconfig(uint32_t speed, bool flow_control)
{
	struct uart_config config;
	int err;

	config.baudrate = speed;
	config.data_bits = UART_CFG_DATA_BITS_8;
	config.flow_ctrl = flow_control ? UART_CFG_FLOW_CTRL_RTS_CTS : UART_CFG_FLOW_CTRL_NONE;
	config.parity = UART_CFG_PARITY_NONE;
	config.stop_bits = UART_CFG_STOP_BITS_1;

	uart_irq_rx_disable(uart_dev);
	uart_irq_tx_disable(uart_dev);
	fw_upload_read_to_clear();
	err = uart_configure(uart_dev, &config);
	if (err == 0) {
		uart_irq_rx_enable(uart_dev);
	}

	return err;
}

static int fw_upload_change_speed(uint8_t hdr)
{
	int err;
	uint32_t hdr_len;
	bool load_payload = false;
	bool recovery = false;
	int len_to_send;
	uint32_t crc;

	err = fw_upload_change_speed_config(
		(struct change_speed_config *)fw_upload.change_speed_buffer,
		uart_dev_data.secondary_speed);
	if (err) {
		return err;
	}

	hdr_len = sizeof(fw_upload.change_speed_buffer);

	fw_upload_gen_crc32_table();
	crc = sys_cpu_to_le32(hdr_len);
	memcpy(cmd5_hdrData + 8, &crc, 4);
	crc = fw_upload_update_crc32(0, (char *)cmd5_hdrData, 12);
	crc = sys_cpu_to_be32(crc);
	memcpy(cmd5_hdrData + 12, &crc, CRC32_LEN);
	crc = fw_upload_update_crc32(0, (char *)fw_upload.change_speed_buffer,
				  (int)sizeof(struct change_speed_config));
	crc = sys_cpu_to_be32(crc);
	memcpy(&fw_upload.change_speed_buffer[sizeof(struct change_speed_config)], &crc, CRC32_LEN);

	while (true) {
		if (fw_upload_recovery_expired()) {
			return -ETIMEDOUT;
		}
		err = fw_upload_wait_for_hdr_sig();
		if (err == -ETIMEDOUT && fw_upload_recovery_expired()) {
			return err;
		}

		if (hdr && (err == 0)) {
			if (load_payload) {
				if (fw_upload.version == VER3) {
					fw_upload.change_speed_buffer_len =
						CMD_HDR_LEN + fw_upload.length;
				}
				return 0;
			}
		} else {
			if (recovery) {
				return -ETIME;
			}

			if (load_payload) {
				LOG_ERR("HDR cannot be received by using second speed. receovery "
					"speed");

				err = fw_upload_uart_reconfig(uart_dev_data.primary_speed,
							      uart_dev_data.primary_flowcontrol);
				if (err) {
					return err;
				}

				load_payload = false;
				recovery = true;
				continue;
			}
		}

		if (err && fw_upload.is_ir_request) {
			continue;
		}

		if (fw_upload.version == VER1) {
			len_to_send = fw_upload_wait_length(0);
			if (len_to_send < 0) {
				return len_to_send;
			}
			if (len_to_send == V1_START_INDICATION) {
				return -EINVAL;
			} else if (len_to_send == 0) {
				continue;
			} else if (len_to_send == CMD_HDR_LEN) {
				memcpy(fw_upload.send_buffer, cmd5_hdrData, CMD_HDR_LEN);
				memcpy(&fw_upload.send_buffer[CMD_HDR_LEN],
				       fw_upload.change_speed_buffer, hdr_len);

				err = fw_upload_write_hdr_and_payload(len_to_send,
								   fw_upload.send_buffer, true);
				if (err < 0) {
					return err;
				}

				LOG_DBG("Change speed to %d", uart_dev_data.secondary_speed);

				err = fw_upload_uart_reconfig(uart_dev_data.secondary_speed,
							      uart_dev_data.secondary_flowcontrol);
				if (err) {
					return err;
				}
				load_payload = true;
			} else {
				fw_upload_write_data(fw_upload.change_speed_buffer, hdr_len);

				LOG_DBG("Change speed to %d", uart_dev_data.secondary_speed);

				err = fw_upload_uart_reconfig(uart_dev_data.secondary_speed,
							      uart_dev_data.secondary_flowcontrol);
				if (err) {
					return err;
				}
				load_payload = true;
			}
		} else if (fw_upload.version == VER3) {
			err = fw_upload_wait_req(true);
			if ((fw_upload.is_ir_request && err) || (hdr && err)) {
				continue;
			}
			if (fw_upload.length && (fw_upload.hdr_sig == V3_HEADER_DATA_REQ)) {
				if (fw_upload.error != 0) {
					fw_upload_send_ack(V3_TIMEOUT_ACK);
					continue;
				}

				fw_upload_send_ack(V3_REQUEST_ACK);
				hdr = true;

				if (fw_upload.length == CMD_HDR_LEN) {
					LOG_DBG("Send CMD5");
					fw_upload_write_data(cmd5_hdrData, fw_upload.length);
					fw_upload.last_offset = fw_upload.offset;
				} else {
					if (fw_upload.length >
					    sizeof(fw_upload.change_speed_buffer)) {
						return -EINVAL;
					}
					LOG_DBG("Send UA RT config");
					fw_upload_write_data(fw_upload.change_speed_buffer,
							     fw_upload.length);

					LOG_DBG("Change speed to %d",
						uart_dev_data.secondary_speed);

					err = fw_upload_uart_reconfig(
						uart_dev_data.secondary_speed,
						uart_dev_data.secondary_flowcontrol);
					if (err) {
						return err;
					}
					load_payload = true;
				}
			}
		}
	}

	return 0;
}

static int fw_upload_v1_send_data(uint16_t len)
{
	uint32_t cmd;
	uint32_t data_len;
	int ret_len;

	memset(fw_upload.send_buffer, 0, sizeof(fw_upload.send_buffer));

	fw_upload.is_cmd7_req = false;
	fw_upload.is_entry_point_req = false;

	if ((fw_upload.fw_length - fw_upload.current_length) < len) {
		len = fw_upload.fw_length - fw_upload.current_length;
	}

	__ASSERT(sizeof(fw_upload.send_buffer) >= len, "V1: Out of sending buffer range (%zu < %u)",
		 sizeof(fw_upload.send_buffer), len);

	if (sizeof(fw_upload.send_buffer) < len) {
		LOG_ERR("V1: Out of sending buffer range (%zu < %u)", sizeof(fw_upload.send_buffer),
			len);
		return -ENOMEM;
	}

	memcpy(fw_upload.send_buffer, fw_upload.fw + fw_upload.current_length, len);
	fw_upload.current_length += len;
	cmd = sys_get_le32(fw_upload.send_buffer);
	if (cmd == CMD7) {
		fw_upload.is_cmd7_req = true;
		data_len = 0;
	} else {
		data_len = fw_upload_get_payload_length(fw_upload.send_buffer);
		if ((data_len > (sizeof(fw_upload.send_buffer) - len)) ||
		    ((data_len + fw_upload.current_length) > fw_upload.fw_length)) {
			LOG_ERR("Invalid FW at %d/%d", fw_upload.current_length,
				fw_upload.fw_length);
			return -EINVAL;
		}
		memcpy(&fw_upload.send_buffer[len], fw_upload.fw + fw_upload.current_length,
		       data_len);
		fw_upload.current_length += data_len;
		if ((fw_upload.current_length < fw_upload.fw_length) &&
		    ((cmd == CMD6) || (cmd == CMD4))) {
			fw_upload.is_entry_point_req = true;
		}
	}

	ret_len = fw_upload_write_hdr_and_payload(len, fw_upload.send_buffer, false);
	LOG_DBG("FW upload %d/%d", fw_upload.current_length, fw_upload.fw_length);

	return ret_len;
}

static int fw_upload_v3_send_data(void)
{
	uint32_t start;

	LOG_DBG("Sending offset %d", fw_upload.offset);
	if (fw_upload.length > sizeof(fw_upload.send_buffer)) {
		return -EINVAL;
	}
	if (fw_upload.offset == fw_upload.last_offset &&
	    (!fw_upload.is_ir_request || fw_upload.current_length != 0)) {
		if (fw_upload.is_ir_request) {
			start = fw_upload.offset - fw_upload.cmd7_change_timeout_len -
				fw_upload.change_speed_buffer_len;
			if (start >= fw_upload.current_length ||
			    MIN(fw_upload.length, fw_upload.fw_length - start) !=
				fw_upload.current_length - start) {
				return -EINVAL;
			}
			fw_upload.length = fw_upload.current_length - start;
		}
		LOG_WRN("Resending offset %d ...", fw_upload.offset);
		fw_upload_write_data(fw_upload.send_buffer, fw_upload.length);
		return fw_upload.length;
	}
	memset(fw_upload.send_buffer, 0, sizeof(fw_upload.send_buffer));
	start = fw_upload.offset - fw_upload.cmd7_change_timeout_len -
		fw_upload.change_speed_buffer_len;
	if (fw_upload.is_ir_request && start != fw_upload.current_length) {
		LOG_ERR("Noncontiguous IR firmware request");
		return -EINVAL;
	}
	if (start >= fw_upload.fw_length) {
		LOG_ERR("Invalid fw offset");
		return -EINVAL;
	}

	if ((fw_upload.length + start) > fw_upload.fw_length) {
		fw_upload.length = fw_upload.fw_length - start;
	}
	__ASSERT(sizeof(fw_upload.send_buffer) >= fw_upload.length,
		 "V3: Out of sending buffer range (%zu < %u)", sizeof(fw_upload.send_buffer),
		 fw_upload.length);

	if (sizeof(fw_upload.send_buffer) < fw_upload.length) {
		LOG_ERR("V3: Out of sending buffer range (%zu < %u)", sizeof(fw_upload.send_buffer),
			fw_upload.length);
		return -ENOMEM;
	}

	memcpy(fw_upload.send_buffer, fw_upload.fw + start, fw_upload.length);
	fw_upload.current_length = start + fw_upload.length;

	fw_upload_write_data(fw_upload.send_buffer, fw_upload.length);
	fw_upload.last_offset = fw_upload.offset;

	return fw_upload.length;
}

static int fw_uploading(const uint8_t *fw, uint32_t fw_length)
{
	int err;
	bool secondary_speed = false;
	int len_to_send;

	fw_upload.wait_hdr_sig = true;
	fw_upload.is_hdr_data = false;
	fw_upload.is_error_case = false;
	fw_upload.is_cmd7_req = false;
	fw_upload.is_entry_point_req = false;
	fw_upload.last_offset = 0xFFFFU;

	err = fw_upload_change_timeout();
	LOG_DBG("Change timeout hdr flag %d (err %d)", fw_upload.wait_hdr_sig, err);
	if (err) {
		return err;
	}

	fw_upload_read_to_clear();

	if (uart_dev_data.secondary_speed &&
	    (uart_dev_data.secondary_speed != uart_dev_data.primary_speed)) {
		LOG_DBG("Change speed to %d", uart_dev_data.secondary_speed);
		err = fw_upload_change_speed(fw_upload.wait_hdr_sig);
		if (err != 0) {
			LOG_ERR("Fail to change speed");
			return err;
		}
		secondary_speed = true;
	}

	fw_upload.fw_length = fw_length;
	fw_upload.current_length = 0;
	fw_upload.fw = fw;

	while (true) {
		if (fw_upload_recovery_expired()) {
			return -ETIMEDOUT;
		}
		err = fw_upload_wait_for_hdr_sig();
		if (err == -ETIMEDOUT && fw_upload_recovery_expired()) {
			return err;
		}
		if (secondary_speed && (err != 0)) {
			return -ETIME;
		}

		secondary_speed = false;
		if (err && fw_upload.is_ir_request) {
			continue;
		}

		if (fw_upload.version == VER1) {
			len_to_send = fw_upload_wait_length(true);
			if (len_to_send < 0) {
				return len_to_send;
			}

			if (len_to_send == V1_START_INDICATION) {
				continue;
			}
			while (len_to_send > 0) {
				len_to_send = fw_upload_v1_send_data(len_to_send);
			}
			if (len_to_send < 0) {
				return len_to_send;
			}
			if (fw_upload.current_length >= fw_upload.fw_length) {
				LOG_DBG("FW download done");
				return 0;
			}
			LOG_ERR("FW download failed");
			return fw_upload.is_ir_request ? -EIO : len_to_send;
		} else if (fw_upload.version == VER3) {
			if (fw_upload.hdr_sig == V3_START_INDICATION) {
				fw_upload_wait_req(false);
				continue;
			}
			err = fw_upload_wait_req(false);
			if (err) {
				LOG_ERR("Fail to wait req");
				return err;
			}
			if (fw_upload.length) {
				if (fw_upload.error == 0) {
					fw_upload_send_ack(V3_REQUEST_ACK);
					err = fw_upload_v3_send_data();
					if (err < 0) {
						LOG_ERR("FW download failed");
						return err;
					}
				} else {
					LOG_DBG("Error occurs %d", fw_upload.error);
					fw_upload_send_ack(V3_TIMEOUT_ACK);
					if (fw_upload.error & BT_MIC_FAIL_BIT) {
						fw_upload.change_speed_buffer_len = 0;
						fw_upload.current_length = 0;
						fw_upload.last_offset = 0;
					}
				}
			} else {
				if (fw_upload.error == 0) {
					if (fw_upload.is_ir_request &&
					    fw_upload.current_length < fw_upload.fw_length) {
						LOG_ERR("IR firmware download incomplete");
						return -EIO;
					}
					fw_upload_send_ack(V3_REQUEST_ACK);
					LOG_DBG("FW download done");
					return 0;
				}
				LOG_DBG("Error occurs %d", fw_upload.error);
				fw_upload_send_ack(V3_TIMEOUT_ACK);
				if (fw_upload.error & BT_MIC_FAIL_BIT) {
					fw_upload.change_speed_buffer_len = 0;
					fw_upload.current_length = 0;
					fw_upload.last_offset = 0;
				}
			}
		} else {
			return -ENOTSUP;
		}
	}
	return -EINVAL;
}

#ifdef CONFIG_BT_NXP_CTRL_BSP_TRIGGER
/* Wait for BT CPU to enter boot-sleep-patch state, then send
 * RTS trigger to wake it up for FW download in coex scenario.
 */
static int fw_upload_wake_bt_from_bootsleep(void)
{
	int err;
	uint8_t c;
	int64_t start = k_uptime_get();

	while ((k_uptime_get() - start) < CONFIG_BT_NXP_CTRL_BSP_WAIT_TIMEOUT) {
		err = fw_upload_read_data_tmo(&c, 1,
					    CONFIG_BT_NXP_CTRL_HDR_SIG_INTERVAL);
		if (err < 0) {
			/* Timeout: no data received - BT CPU has entered BSP sleep.
			 * Proceed to send wakeup trigger.
			 */
			goto send_bsp_trigger;
		}

		LOG_DBG("HDR SIG 0x%02X received, BT CPU still awake", c);
	}

	LOG_WRN("Timeout waiting for BT CPU to enter BSP sleep, sending trigger anyway");

send_bsp_trigger:
	err = uart_line_ctrl_set(uart_dev, UART_LINE_CTRL_RTS, 0);
	if (err) {
		LOG_ERR("Fail to set RTS low, err %d", err);
		return err;
	}

	k_sleep(K_MSEC(CONFIG_BT_NXP_CTRL_BSP_RTS_PULSE_MS));

	err = uart_line_ctrl_set(uart_dev, UART_LINE_CTRL_RTS, 1);
	if (err) {
		LOG_ERR("Fail to set RTS high, err %d", err);
		return err;
	}

	return 0;
}
#endif /* CONFIG_BT_NXP_CTRL_BSP_TRIGGER */

static void bt_nxp_ctlr_uart_isr(const struct device *unused, void *user_data)
{
	int err = 0;
	int count = 0;

	ARG_UNUSED(unused);
	ARG_UNUSED(user_data);

	while (true) {
		uart_irq_update(uart_dev);

		if (uart_irq_rx_ready(uart_dev) <= 0) {
			break;
		}

		err = uart_fifo_read(uart_dev, &fw_upload.rx.buffer[fw_upload.rx.head], 1);
		if (err == 1) {
			fw_upload.rx.head++;
			fw_upload.rx.head = fw_upload.rx.head % sizeof(fw_upload.rx.buffer);
			count++;
		} else {
			break;
		}
	}

	while (count > 0) {
		k_sem_give(&fw_upload.rx.sem);
		count--;
	}
}

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), sdio_reset_gpios) ||                                          \
	DT_NODE_HAS_PROP(DT_DRV_INST(0), w_disable_gpios)
/**
 * @brief Initialize power control GPIOs for Bluetooth controller
 *
 * Configures and toggles sdio_reset and w_disable GPIOs to power up
 * the Bluetooth controller. This performs a power-on-reset sequence.
 *
 * @return 0 on success, negative errno on failure
 */
static int bt_nxp_init_power_gpios(void)
{
	int err;

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), sdio_reset_gpios)
	/* Check BT REG_ON gpio instance */
	if (!gpio_is_ready_dt(&sdio_reset)) {
		LOG_ERR("Error: failed to configure sdio_reset %s pin %d", sdio_reset.port->name,
			sdio_reset.pin);
		return -EIO;
	}

	/* Configure sdio_reset as output */
	err = gpio_pin_configure_dt(&sdio_reset, GPIO_OUTPUT);
	if (err) {
		LOG_ERR("Error: failed to configure sdio_reset %s pin %d err %d",
			sdio_reset.port->name, sdio_reset.pin, err);
		return err;
	}

	err = gpio_pin_set_dt(&sdio_reset, 0);
	if (err) {
		return err;
	}
#endif /* DT_NODE_HAS_PROP(DT_DRV_INST(0), sdio_reset_gpios) */

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), w_disable_gpios)
	/* Check BT REG_ON gpio instance */
	if (!gpio_is_ready_dt(&w_disable)) {
		LOG_ERR("Error: failed to configure w_disable %s pin %d", w_disable.port->name,
			w_disable.pin);
		return -EIO;
	}

	/* Configure w_disable as output */
	err = gpio_pin_configure_dt(&w_disable, GPIO_OUTPUT);
	if (err) {
		LOG_ERR("Error: failed to configure w_disable %s pin %d err %d",
			w_disable.port->name, w_disable.pin, err);
		return err;
	}

	err = gpio_pin_set_dt(&w_disable, 0);
	if (err) {
		return err;
	}
#endif /* DT_NODE_HAS_PROP(DT_DRV_INST(0), w_disable_gpios) */

	/* Wait for reset done */
	k_sleep(K_MSEC(100));

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), sdio_reset_gpios)
	err = gpio_pin_set_dt(&sdio_reset, 1);
	if (err) {
		return err;
	}
#endif /* DT_NODE_HAS_PROP(DT_DRV_INST(0), sdio_reset_gpios) */

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), w_disable_gpios)
	err = gpio_pin_set_dt(&w_disable, 1);
	if (err) {
		return err;
	}
#endif /* DT_NODE_HAS_PROP(DT_DRV_INST(0), w_disable_gpios) */
	return 0;
}
#endif /* DT_NODE_HAS_PROP sdio_reset_gpios || w_disable_gpios */

/* Retry host UART finalization without resetting a running controller. */
static int bt_nxp_finalize_uart(void)
{
	int err;
	int64_t wait_ms = CONFIG_BT_H4_NXP_CTLR_WAIT_TIME_AFTER_UPLOAD;
	uint32_t speed = DT_PROP(DT_INST_GPARENT(0), current_speed);
	bool flowcontrol = (bool)DT_PROP_OR(DT_DRV_INST(0), hw_flow_control, false);

	if (fw_upload_recovery_expired()) {
		return -ETIMEDOUT;
	}

	/* uart_configure() itself has no timeout; check the deadline afterward. */
	err = fw_upload_uart_reconfig(speed, flowcontrol);
	uart_irq_rx_disable(uart_dev);
	uart_irq_tx_disable(uart_dev);
	fw_upload_read_to_clear();
	if (err != 0) {
		return err;
	}
	if (fw_upload.recovery_deadline != 0) {
		int64_t remaining = fw_upload.recovery_deadline - k_uptime_get();

		if (remaining <= 0) {
			return -ETIMEDOUT;
		}
		wait_ms = MIN(wait_ms, remaining);
	}
	k_sleep(K_MSEC(wait_ms));
	if (fw_upload_recovery_expired()) {
		return -ETIMEDOUT;
	}

	fw_upload.uart_finalization_pending = false;
	return 0;
}

static int bt_nxp_ctlr_init(bool is_ir_req)
{
	int err;
	uint32_t speed;
	bool flowcontrol_of_hci;

	if (!device_is_ready(uart_dev)) {
		return -ENODEV;
	}

	speed = DT_PROP(DT_INST_GPARENT(0), current_speed);
	uart_dev_data.primary_speed = DT_PROP_OR(DT_DRV_INST(0), fw_download_primary_speed, speed);
	uart_dev_data.secondary_speed =
		DT_PROP_OR(DT_DRV_INST(0), fw_download_secondary_speed, speed);

	flowcontrol_of_hci = (bool)DT_PROP_OR(DT_DRV_INST(0), hw_flow_control, false);
	uart_dev_data.primary_flowcontrol =
		(bool)DT_PROP_OR(DT_DRV_INST(0), fw_download_primary_flowcontrol, false);
	uart_dev_data.secondary_flowcontrol =
		(bool)DT_PROP_OR(DT_DRV_INST(0), fw_download_secondary_flowcontrol, false);

#if DT_NODE_HAS_PROP(DT_DRV_INST(0), sdio_reset_gpios) ||                                          \
	DT_NODE_HAS_PROP(DT_DRV_INST(0), w_disable_gpios)
	bool power_reset = !is_ir_req;

	/* A missing ACK is not permission to reset the shared Wi-Fi CPU. */
	if (IS_ENABLED(CONFIG_BT_HCI_NXP_IR_ENABLE_PDN_TOGGLE) &&
	    !fw_upload.ir_ack_unknown) {
		power_reset = true;
	}

	if (power_reset) {
		err = bt_nxp_init_power_gpios();
		if (err != 0) {
			return err;
		}
	}
#endif /* DT_NODE_HAS_PROP sdio_reset_gpios || w_disable_gpios */

	uart_irq_rx_disable(uart_dev);
	uart_irq_tx_disable(uart_dev);

	fw_upload.rx.head = 0;
	fw_upload.rx.tail = 0;

	k_sem_init(&fw_upload.rx.sem, 0, sizeof(fw_upload.rx.buffer));

	err = uart_irq_callback_set(uart_dev, bt_nxp_ctlr_uart_isr);
	if (err) {
		goto cleanup;
	}

	made_table = false;
	fw_upload.version = 0;
	fw_upload.cmd7_change_timeout_len = 0;
	fw_upload.change_speed_buffer_len = 0;
	fw_upload.baudrate_updated = false;

	err = fw_upload_uart_reconfig(uart_dev_data.primary_speed,
				      uart_dev_data.primary_flowcontrol);
	if (err) {
		LOG_ERR("Fail to config uart");
		goto cleanup;
	}

	uart_irq_rx_enable(uart_dev);

#ifdef CONFIG_BT_NXP_CTRL_BSP_TRIGGER
	/* Skip BSP wakeup after independent reset. */
	if (!is_ir_req) {
		err = fw_upload_wake_bt_from_bootsleep();
		if (err != 0) {
			LOG_ERR("Fail to wake BT CPU from boot sleep");
			goto cleanup;
		}
	}
#endif /* CONFIG_BT_NXP_CTRL_BSP_TRIGGER */
	err = fw_uploading(bt_fw_bin, bt_fw_bin_len);

	if (err) {
		LOG_ERR("Fail to upload firmware");
		goto cleanup;
	}

	if (is_ir_req) {
		/* Protocol completion is irreversible, even if finalization times out. */
		fw_upload.firmware_loaded = true;
		fw_upload.uart_finalization_pending = true;
	} else {
		err = fw_upload_uart_reconfig(speed, flowcontrol_of_hci);
		if (err) {
			goto cleanup;
		}
	}

cleanup:
	uart_irq_rx_disable(uart_dev);
	uart_irq_tx_disable(uart_dev);
	fw_upload_read_to_clear();
	if (err) {
		return err;
	}

	if (is_ir_req) {
		return bt_nxp_finalize_uart();
	}

	k_sleep(K_MSEC(CONFIG_BT_H4_NXP_CTLR_WAIT_TIME_AFTER_UPLOAD));

	return fw_upload_recovery_expired() ? -ETIMEDOUT : 0;
}

#if defined(CONFIG_HCI_NXP_SET_CAL_DATA)

static int bt_nxp_set_calibration_data_annex55(struct bt_hci_lockstep *ls)
{
	BT_HCI_PKT_CMD_DEFINE(cmd, HCI_CMD_STORE_BT_CAL_DATA_PARAM_LENGTH);
	uint16_t opcode = BT_OP(BT_OGF_VS, HCI_CMD_STORE_BT_CAL_DATA_OCF);
	int ret;

	const uint8_t hci_cal_data_annex55[HCI_CMD_STORE_BT_CAL_DATA_PARAM_LENGTH] = {
#if defined(CONFIG_BT_NXP_NW612)
			0x00,        /* Sequence Number : 0x00 */
			0x01,        /* Action : 0x01 */
			0x01,        /* Type : Not use CheckSum */
			0x1C,        /* File Length : 0x1C */
			0x37,        /* BT Annex Type : BT CFG */
			0x33,        /* Checksum : 0x71 */
			0x1C,        /* Annex Length LSB: 0x001C */
			0x00,        /* Annex Length MSB: 0x001C */
			0x00,        /* Pointer For Next Annex[0] : 0x00000000 */
			0x00,        /* Pointer For Next Annex[1] : 0x00000000 */
			0x00,        /* Pointer For Next Annex[2] : 0x00000000 */
			0x00,        /* Pointer For Next Annex[3] : 0x00000000 */
			0x01,        /* Annex Version : 0x01 */
			0x81,        /* External Xtal Calibration Value : 0x7d */
			0x0D,        /* Initial TX Power : 13 */
			0x07,        /* Front End Loss : 0x07 */
			0x28,        /* BT Options : */
							/* BIT[0] Force Class 2 operation = 0 */
							/* BIT[1] Disable Pwr-ctrl for class 2=0 */
							/* BIT[2] MiscFlg(to indicate ext.XTAL)=0 */
							/* BIT[3] Used Internal Sleep Clock = 1 */
							/* BIT[4] BT AOA location support = 0 */
							/* BIT[5] Force Class 1 mode = 1 */
							/* BIT[7:6] Reserved */
			0x00,        /* AOANumberOfAntennas: 0x00 */
			0x00,        /* RSSI Golden Low : 0 */
			0x00,        /* RSSI Golden High : 0 */
			0xC0,        /* UART Baud Rate[0] : 0x002DC6C0(3000000) */
			0xC6,        /* UART Baud Rate[1] : 0x002DC6C0(3000000) */
			0x2D,        /* UART Baud Rate[2] : 0x002DC6C0(3000000) */
			0x00,        /* UART Baud Rate[3] : 0x002DC6C0(3000000) */
			0x00,        /* BdAddress[0] : 0x000000000000 */
			0x00,        /* BdAddress[1] : 0x000000000000 */
			0x00,        /* BdAddress[2] : 0x000000000000 */
			0x00,        /* BdAddress[3] : 0x000000000000 */
			0x00,        /* BdAddress[4] : 0x000000000000 */
			0x00,        /* BdAddress[5] : 0x000000000000 */
			0xF0,        /* Encr_Key_Len[3:0]: MinEncrKeyLen = 0x0 */
						 /* ExEncrKeyLen = 0xF */
			0x00,        /* RegionCode : 0x00 */
#elif defined(CONFIG_BT_NXP_IW416)
			0x00,        /* Sequence Number : 0x00 */
			0x01,        /* Action : 0x01 */
			0x01,        /* Type : Not use CheckSum */
			0x1C,        /* File Length : 0x1C */
			0x37,        /* BT Annex Type : BT CFG */
			0x33,        /* Checksum : 0x71 */
			0x1C,        /* Annex Length LSB: 0x001C */
			0x00,        /* Annex Length MSB: 0x001C */
			0x00,        /* Pointer For Next Annex[0] : 0x00000000 */
			0x00,        /* Pointer For Next Annex[1] : 0x00000000 */
			0x00,        /* Pointer For Next Annex[2] : 0x00000000 */
			0x00,        /* Pointer For Next Annex[3] : 0x00000000 */
			0x01,        /* Annex Version : 0x01 */
			0x00,        /* External Xtal Calibration Value */
			0x03,        /* Initial TX Power : 0x03 */
			0x03,        /* Front End Loss : 0x03 */
			0x00,        /* BT Options : */
							/* BIT[0] Force Class 2 operation = 0 */
							/* BIT[1] Disable Pwr Ctrl for class 2=0 */
							/* BIT[2] MiscFlg(to indicate ext.XTAL)=0 */
							/* BIT[3] Used Internal Sleep Clock = 0 */
							/* BIT[4] BT AOA location support = 0 */
							/* BIT[5] Force Class 1 mode = 0 */
							/* BIT[7:6] Reserved */
			0x00,        /* AOANumberOfAntennas: 0x00 */
			0xBA,        /* RSSI Golden Low : 0 */
			0xCE,        /* RSSI Golden High : 0 */
			0xC0,        /* UART Baud Rate[0] : 0x002DC6C0(3000000) */
			0xC6,        /* UART Baud Rate[1] : 0x002DC6C0(3000000) */
			0x2D,        /* UART Baud Rate[2] : 0x002DC6C0(3000000) */
			0x00,        /* UART Baud Rate[3] : 0x002DC6C0(3000000) */
			0x00,        /* BdAddress[0] : 0x000000000000 */
			0x00,        /* BdAddress[1] : 0x000000000000 */
			0x00,        /* BdAddress[2] : 0x000000000000 */
			0x00,        /* BdAddress[3] : 0x000000000000 */
			0x00,        /* BdAddress[4] : 0x000000000000 */
			0x00,        /* BdAddress[5] : 0x000000000000 */
			0xF0,        /* Encr_Key_Len[3:0]: MinEncrKeyLen = 0x0 */
						 /* ExEncrKeyLen = 0xF */
			0x00,        /* RegionCode : 0x00 */
#else
#error "BT Calibration data (annex-55) is not given for selected chipset"
#endif
	};

	net_buf_simple_add_mem(&cmd, hci_cal_data_annex55, HCI_CMD_STORE_BT_CAL_DATA_PARAM_LENGTH);

	ret = bt_hci_lockstep_cmd_send_sync(ls, opcode, &cmd, NULL);
	if (ret) {
		LOG_ERR("Failed to send set-calibration cmd (err %d)", ret);
		return ret;
	}

	(void)k_msleep(CONFIG_BT_H4_NXP_CTLR_WAIT_TIME_AFTER_BAUDRATE_UPDATE);

	return 0;
}
#endif /*CONFIG_HCI_NXP_SET_CAL_DATA*/

#if defined(CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100)

static int bt_nxp_set_calibration_data_annex100(struct bt_hci_lockstep *ls)
{
	BT_HCI_PKT_CMD_DEFINE(cmd, HCI_CMD_STORE_BT_CAL_DATA_PARAM_ANNEX100_LENGTH);
	const uint8_t hci_cal_data_annex100[HCI_CMD_STORE_BT_CAL_DATA_PARAM_ANNEX100_LENGTH] = {
#if defined(CONFIG_BT_NXP_NW612)
		0x64,                   /* Annex Type : 0x64 */
		0x83,                   /* Checksum */
		0x10, 0x00,             /* Length */
		0x00, 0x00, 0x00, 0x00, /* Pointer for next Annex-Structure */
		0x01,                   /* Ext PA Present (1 bit) + */
								/* Ext. PA Gain (7 bits) */
		0x00,                   /* Ext Antenna Gain(1 bit) + */
								/* Ext. Antenna Gain Val(4 bits) */
		0x04, 0x00,             /* BT / LE Ext PA FEM CTRL Bitmask */
		0x01,                   /* Ext LNA Present (1 bit) + */
								/* Ext LNA Gain (7 bits) */
		0x00,                   /* Reserved */
		0x04, 0x00              /* BT / LE Ext LNA FEM CTRL Bitmask */
#elif defined(CONFIG_BT_NXP_IW416)
		0x64,                   /* Annex Type : 0x64 */
		0x83,                   /* Checksum */
		0x10, 0x00,             /* Length */
		0x00, 0x00, 0x00, 0x00, /* Pointer for next Annex-Structure */
		0x01,                   /* Ext PA Present (1 bit) + */
								/* Ext. PA Gain (7 bits) */
		0x00,                   /* Ext Antenna Gain(1 bit) + */
								/* Ext. Antenna Gain Val (4 bits) */
		0x0C, 0x00,             /* BT / LE Ext PA FEM CTRL Bitmask */
		0x01,                   /* Ext LNA Present (1 bit) + */
								/* Ext LNA Gain (7 bits) */
		0x00,                   /* Reserved */
		0x0C, 0x00              /* BT/LE Ext LNA FEM CTRL Bitmask */
#else
#error "BT Calibration data (annex-100) is not given for selected chipset"
#endif
	};

	uint16_t opcode = BT_OP(BT_OGF_VS, HCI_CMD_STORE_BT_CAL_DATA_ANNEX100_OCF);
	int ret;

	net_buf_simple_add_mem(&cmd, hci_cal_data_annex100,
			       HCI_CMD_STORE_BT_CAL_DATA_PARAM_ANNEX100_LENGTH);

	ret = bt_hci_lockstep_cmd_send_sync(ls, opcode, &cmd, NULL);
	if (ret) {
		LOG_ERR("Failed to send set-calibration cmd (err %d)", ret);
		return ret;
	}

	return 0;
}
#endif /* defined(CONFIG_HCI_NXP_SET_CAL_DATA_ANNEX100) */

#if defined(CONFIG_HCI_NXP_CONFIG_IR)
static int bt_nxp_configure_ir(struct bt_hci_lockstep *ls)
{
	const uint8_t hci_configure_ir[HCI_CMD_BT_CONFIG_IR_LENGTH] = {
		HCI_CMD_BT_CONFIG_IR_MODE,
		HCI_CMD_BT_CONFIG_IR_PARAM
	};
	BT_HCI_PKT_CMD_DEFINE(cmd, HCI_CMD_BT_CONFIG_IR_LENGTH);
	int err;

	LOG_DBG("Configuring IR");

	net_buf_simple_add_mem(&cmd, hci_configure_ir, HCI_CMD_BT_CONFIG_IR_LENGTH);

	err = bt_hci_lockstep_cmd_send_sync(ls, HCI_CMD_BT_CONFIG_IR_OPCODE, &cmd, NULL);
	if (err) {
		LOG_DBG("Failed to send config IR cmd (err %d)", err);
		return err;
	}

	return 0;
}

static int fw_check_ir_trigger_event(void)
{
	int err = 0;
	uint8_t ir_event_ack[IR_TRIGGER_EVENT_SIZE];

	/* Read the entire IR trigger event data at once */
	err = fw_upload_read_data(ir_event_ack, IR_TRIGGER_EVENT_SIZE);
	if (err < 0) {
		LOG_ERR("Failed to read IR trigger event data");
		return err;
	}

	LOG_HEXDUMP_DBG(ir_event_ack, sizeof(ir_event_ack), "IR Evt data");
	/* Match the complete H:4 Command Complete framing, IR opcode and status.
	 * Matching only the final two bytes can mistake unrelated input for an ACK.
	 */
	if (ir_event_ack[0] != BT_HCI_H4_EVT ||
	    ir_event_ack[1] != BT_HCI_EVT_CMD_COMPLETE || ir_event_ack[2] != 4U ||
	    ir_event_ack[4] != 0xfcU || ir_event_ack[5] != IR_TRIGGER_BYTE5_EXPECTED ||
	    ir_event_ack[6] != IR_TRIGGER_BYTE6_EXPECTED) {
		LOG_ERR("IR trigger failed, status bytes: %02x %02x", ir_event_ack[5],
			ir_event_ack[6]);
		return -EINVAL;
	}

	LOG_DBG("IR trigger event received successfully");

	return err;
}

/* Caller holds ctlr_lock; also used by automatic IR during transport setup. */
static int trigger_ir_locked(const struct device *dev)
{
	int err;
	uint8_t ir_trigger_buf[] = {0x01, 0xfc, 0xfc, 0x00}; /* IR trigger sequence */

	if (dev != uart_dev) {
		return -EINVAL;
	}
	if (!device_is_ready(dev)) {
		return -ENODEV;
	}
	if (!fw_upload.is_setup_done) {
		return -EAGAIN;
	}

	/*
	 * The caller must disable the BT host stack before calling this API.
	 * Return an error if the host stack is still active before initiating IR.
	 */
	if (fw_upload.hci_opened) {
		LOG_ERR("BT host stack is still active. Disable it before triggering IR.");
		return -EAGAIN;
	}

	/*
	 * Flush RX buffer to discard stale data from previous FW download
	 * session as we are going to use buffer to check for IR trigger ack
	 */
	fw_upload_read_to_clear();

	/*
	 * Enable RX interrupts to receive IR trigger response and set the
	 * callback handler
	 */
	err = uart_irq_callback_set(uart_dev, bt_nxp_ctlr_uart_isr);
	if (err != 0) {
		return err;
	}
	uart_irq_rx_enable(uart_dev);

	/* Once any command byte is sent, the old setup can no longer be trusted.
	 * Keep IR provenance even if its ACK is lost. A later init may only try
	 * the bounded bootloader protocol, never reuse setup or blindly resend IR.
	 */
	fw_upload.is_setup_done = false;
	fw_upload.firmware_loaded = false;
	fw_upload.uart_finalization_pending = false;
	fw_upload.baudrate_updated = false;
	fw_upload.is_ir_request = true;
	fw_upload.ir_ack_unknown = true;
#if defined(CONFIG_BT_HCI_NXP_IR_RECOVERY_TIMEOUT)
	fw_upload.recovery_deadline = k_uptime_get() + CONFIG_BT_HCI_NXP_IR_RECOVERY_TIMEOUT;
#endif
	LOG_DBG("Triggering IR.");
	ARRAY_FOR_EACH(ir_trigger_buf, i) {
		uart_poll_out(dev, ir_trigger_buf[i]);
	}

	LOG_DBG("Check IR trigger event.");
	err = fw_check_ir_trigger_event();
	/* The user's wait before bt init has no recovery deadline. */
	fw_upload.recovery_deadline = 0;
	if (err != 0) {
		uart_irq_rx_disable(uart_dev);
		LOG_ERR("IR ACK unconfirmed (err %d); bt init may probe bootloader, no PDN reset",
			err);
		return err;
	}

	uart_irq_rx_disable(uart_dev);

	fw_upload.ir_ack_unknown = false;
	shell_ir_generation = bt_nxp_shell_ir_ack();

	LOG_DBG("IR trigger successful. Do bt init from app to initialize stack");

	return 0;
}

int bt_nxp_trigger_ir(const struct device *dev)
{
	int err;

	k_mutex_lock(&ctlr_lock, K_FOREVER);
	err = trigger_ir_locked(dev);
	k_mutex_unlock(&ctlr_lock);
	return err;
}
#else
int bt_nxp_trigger_ir(const struct device *dev)
{
	ARG_UNUSED(dev);
	return -ENODEV;
}
#endif /* defined(CONFIG_HCI_NXP_CONFIG_IR) */

static int transport_setup_locked(const struct device *dev)
{
	int ret = 0;

	if (dev != uart_dev) {
		return -EINVAL;
	}

	/* If setup was already done earlier, for a subsequent bt disable and bt
	 * enable trigger IR to reload the controller FW. On success,
	 * bt_nxp_trigger_ir() clears is_setup_done, so the block below re-runs the
	 * FW download.
	 */
#if defined(CONFIG_HCI_NXP_TRIGGER_IR_ON_BT_INIT)
	if (fw_upload.is_setup_done) {
		LOG_DBG("Trigger IR on BT Init");
		ret = trigger_ir_locked(dev);
		if (ret != 0) {
			LOG_ERR("IR trigger failed: %d", ret);
			return ret;
		}
	}
#endif

	bt_nxp_shell_recovery_begin(shell_ir_generation);
	if (!fw_upload.is_setup_done &&
	    (!fw_upload.firmware_loaded || fw_upload.uart_finalization_pending)) {
		LOG_DBG("HCI Transport Setup (IR request: %d)", fw_upload.is_ir_request);
#if defined(CONFIG_BT_HCI_NXP_IR_RECOVERY_TIMEOUT)
		if (fw_upload.is_ir_request) {
			fw_upload.recovery_deadline =
				k_uptime_get() + CONFIG_BT_HCI_NXP_IR_RECOVERY_TIMEOUT;
		}
#endif
		if (fw_upload.firmware_loaded) {
			ret = bt_nxp_finalize_uart();
		} else {
			ret = bt_nxp_ctlr_init(fw_upload.is_ir_request);
		}
		fw_upload.recovery_deadline = 0;
		if (ret != 0) {
			LOG_ERR("BT download failed: %d", ret);
			return ret;
		}
		fw_upload.firmware_loaded = true;
	}

	/* Preserve IR provenance through vendor-open failure and teardown. */
	fw_upload.hci_opened = true;

	return ret;
}

int bt_hci_transport_setup(const struct device *dev)
{
	int ret;

	k_mutex_lock(&ctlr_lock, K_FOREVER);
	ret = transport_setup_locked(dev);
	if (ret != 0 && dev == uart_dev) {
		uart_irq_rx_disable(uart_dev);
		uart_irq_tx_disable(uart_dev);
		fw_upload.hci_opened = false;
		if (fw_upload.is_ir_request) {
			/* Keep the real ACK token while transport finalization is pending. */
			bt_nxp_shell_recovery_retry(shell_ir_generation);
		} else {
			bt_nxp_shell_recovery_cancel(shell_ir_generation);
			shell_ir_generation = 0;
		}
	}
	k_mutex_unlock(&ctlr_lock);
	return ret;
}

int bt_hci_transport_teardown(const struct device *dev)
{
	if (dev != uart_dev) {
		return -EINVAL;
	}

	k_mutex_lock(&ctlr_lock, K_FOREVER);
	LOG_DBG("HCI interface shutdown");
	fw_upload.hci_opened = false;
	bt_nxp_shell_recovery_cancel(shell_ir_generation);
	shell_ir_generation = 0;
	k_mutex_unlock(&ctlr_lock);

	return 0;
}

#define BT_HCI_VSC_BAUDRATE_UPDATE_LENGTH 4
#define BT_HCI_VSC_BAUDRATE_UPDATE_OPCODE BT_OP(BT_OGF_VS, 0x09)

static int bt_hci_baudrate_update(struct bt_hci_lockstep *ls, uint32_t baudrate)
{
	BT_HCI_PKT_CMD_DEFINE(cmd, BT_HCI_VSC_BAUDRATE_UPDATE_LENGTH);
	int err;

	net_buf_simple_add_le32(&cmd, baudrate);

	err = bt_hci_lockstep_cmd_send_sync(ls, BT_HCI_VSC_BAUDRATE_UPDATE_OPCODE, &cmd, NULL);
	if (err) {
		LOG_ERR("Fail to send baudrate update cmd");
		return err;
	}

	return 0;
}

static int vnd_open_locked(const struct device *dev, const struct device *uart,
			   struct bt_hci_lockstep *ls)
{
	int err;
	uint32_t default_speed;
	uint32_t operation_speed;
	bool flowcontrol_of_hci;

	ARG_UNUSED(dev);

	if (uart != uart_dev) {
		return -EINVAL;
	}

	if (!device_is_ready(uart_dev)) {
		return -ENODEV;
	}

	default_speed = DT_PROP(DT_INST_GPARENT(0), current_speed);
	operation_speed = DT_PROP_OR(DT_DRV_INST(0), hci_operation_speed, default_speed);
	flowcontrol_of_hci = (bool)DT_PROP_OR(DT_DRV_INST(0), hw_flow_control, false);

	if (operation_speed == default_speed) {
		fw_upload.is_setup_done = true;
		return 0;
	}

	if (!fw_upload.is_setup_done && !fw_upload.baudrate_updated) {
		err = bt_hci_baudrate_update(ls, operation_speed);
		if (err) {
			return err;
		}

		fw_upload.baudrate_updated = true;
		 /* BT waiting time after controller bandrate updated */
		(void)k_msleep(CONFIG_BT_H4_NXP_CTLR_WAIT_TIME_AFTER_BAUDRATE_UPDATE);
	}

	err = fw_upload_uart_reconfig(operation_speed, flowcontrol_of_hci);
	if (err) {
		LOG_ERR("Fail to update uart bandrate");
		return err;
	}

	if (!fw_upload.is_setup_done) {
		err = bt_nxp_set_calibration_data_annex55(ls);
		if (err) {
			LOG_ERR("Fail to load annex-55 calibration data");
			return err;
		}

		err = bt_nxp_set_calibration_data_annex100(ls);
		if (err) {
			LOG_ERR("Fail to load annex-100 calibration data");
			return err;
		}

#if defined(CONFIG_HCI_NXP_CONFIG_IR)
		err = bt_nxp_configure_ir(ls);
		if (err) {
			LOG_ERR("Fail to configure IR");
			return err;
		}
#endif

#if defined(CONFIG_BT_NXP_CTRL_WAKE_ON_BT)
#if DT_NODE_HAS_PROP(DT_DRV_INST(0), wakeup_bt_gpios)
	struct gpio_dt_spec wakeup = GPIO_DT_SPEC_GET(DT_DRV_INST(0), wakeup_bt_gpios);

	LOG_DBG("Configuring Wakeup IOs");
	if (!gpio_is_ready_dt(&wakeup)) {
		LOG_ERR("Error: failed to configure wakeup %s pin %d", wakeup.port->name,
			wakeup.pin);
		return -EIO;
	}

	/* Configure wakeup gpio as input  */
	err = gpio_pin_configure_dt(&wakeup, GPIO_INPUT);
	if (err) {
		LOG_ERR("Error %d: failed to configure wakeup %s pin %d", err,
			wakeup.port->name, wakeup.pin);
		return err;
	}

	err = gpio_pin_set_dt(&wakeup, 0);
	if (err) {
		return err;
	}

	/* Configure wakeup gpio interrupt */
	err = gpio_pin_interrupt_configure_dt(&wakeup, GPIO_INT_EDGE_FALLING);
	if (err) {
		return err;
	}

	/* Set wakeup gpio callback function */
	gpio_init_callback(&bt_wakeup_callback, gpio_wakeup_callback_bt, BIT(wakeup.pin));
	err = gpio_add_callback_dt(&wakeup, &bt_wakeup_callback);
	if (err) {
		return err;
	}
#endif

#if (defined(CONFIG_BT_NXP_CTRL_WAKE_ON_BT_LED_BLINK))
	LOG_DBG("Configuring LED0 for BT Activity");
	if (!gpio_is_ready_dt(&led_gpio)) {
		return 0;
	}

	err = gpio_pin_configure_dt(&led_gpio, GPIO_OUTPUT_ACTIVE);
	if (err < 0) {
		return 0;
	}

	/* Setting the default value for LED0 to off*/
	gpio_pin_set_dt(&led_gpio, 0);

	k_work_init_delayable(&led_blink_work, led_blink_cb);
#endif /* CONFIG_BT_NXP_CTRL_WAKE_ON_BT_LED_BLINK */
#endif /* CONFIG_BT_NXP_CTRL_WAKE_ON_BT */
		fw_upload.is_setup_done = true;
	}

	return 0;
}

int bt_h4_vnd_open(const struct device *dev, const struct device *uart, struct bt_hci_lockstep *ls)
{
	int ret;

	k_mutex_lock(&ctlr_lock, K_FOREVER);
	if (uart == uart_dev && !fw_upload.hci_opened) {
		ret = -EAGAIN;
	} else {
		ret = vnd_open_locked(dev, uart, ls);
	}
	if (ret == 0) {
		/* Includes successful early returns (e.g. optional activity LED). */
		fw_upload.is_setup_done = true;
		fw_upload.is_ir_request = false;
		fw_upload.ir_ack_unknown = false;
		bt_nxp_shell_recovery_open(shell_ir_generation);
	} else if (uart == uart_dev) {
		uart_irq_rx_disable(uart_dev);
		uart_irq_tx_disable(uart_dev);
		fw_upload.hci_opened = false;
		/* Firmware is already loaded: retry only vendor setup, not PDN/download. */
		if (fw_upload.is_ir_request) {
			bt_nxp_shell_recovery_retry(shell_ir_generation);
		} else {
			bt_nxp_shell_recovery_cancel(shell_ir_generation);
			shell_ir_generation = 0;
		}
	}
	k_mutex_unlock(&ctlr_lock);
	return ret;
}
