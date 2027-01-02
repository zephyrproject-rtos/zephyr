/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbh.h>

#include "usbh_device.h"
#include "vendor_device.h"
#include "vendor_host.h"
#include "vendor_protocol.h"

LOG_MODULE_REGISTER(vendor_sample, LOG_LEVEL_INF);
USBH_CONTROLLER_DEFINE(uhs_ctx_data, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));
static struct usbh_context *const uhs_ctx = &uhs_ctx_data;

/* Endpoint indices used with the vendor host transfer API */
#define VENDOR_BULK_EP_IDX 1
#define VENDOR_INTR_EP_IDX 2

/* Maximum payload carried in a single USB frame for this sample */
#define VENDOR_EPT_DATA_SIZE 64

/* Semaphore / result state for Bulk transfers */
static K_SEM_DEFINE(bulk_done_sem, 0, 1);
static int bulk_xfer_err;
static size_t bulk_xfer_len;
static uint8_t bulk_rx_buf[VENDOR_EPT_DATA_SIZE];

/* Semaphore / result state for Interrupt transfers */
static K_SEM_DEFINE(intr_done_sem, 0, 1);
static int intr_xfer_err;
static uint8_t intr_rx_buf[VENDOR_EPT_DATA_SIZE];
static size_t intr_rx_len;

/* ------------------------------------------------------------------ */
/*  Transfer callbacks                                                 */
/* ------------------------------------------------------------------ */

static int bulk_write_cb(struct usb_device *const udev, struct uhc_transfer *const transfer)
{
	bulk_xfer_err = transfer->err;
	bulk_xfer_len = 0;

	if (transfer->buf != NULL) {
		usbh_xfer_buf_free(udev, transfer->buf);
		transfer->buf = NULL;
	}

	(void)uhc_xfer_unref(transfer);
	k_sem_give(&bulk_done_sem);

	return 0;
}

static int bulk_read_cb(struct usb_device *const udev, struct uhc_transfer *const transfer)
{
	uint8_t *dst = transfer->priv;

	bulk_xfer_err = transfer->err;
	bulk_xfer_len = 0;

	if ((transfer->err == 0) && (transfer->buf != NULL) && (dst != NULL)) {
		bulk_xfer_len = MIN(transfer->buf->len, VENDOR_EPT_DATA_SIZE);
		memcpy(dst, transfer->buf->data, bulk_xfer_len);
	}

	if (transfer->buf != NULL) {
		usbh_xfer_buf_free(udev, transfer->buf);
		transfer->buf = NULL;
	}

	(void)uhc_xfer_unref(transfer);
	k_sem_give(&bulk_done_sem);

	return 0;
}

static int intr_read_cb(struct usb_device *const udev, struct uhc_transfer *const transfer)
{
	intr_xfer_err = transfer->err;
	intr_rx_len = 0;

	if ((transfer->err == 0) && (transfer->buf != NULL)) {
		intr_rx_len = MIN(transfer->buf->len, sizeof(intr_rx_buf));
		memcpy(intr_rx_buf, transfer->buf->data, intr_rx_len);
	}

	if (transfer->buf != NULL) {
		usbh_xfer_buf_free(udev, transfer->buf);
		transfer->buf = NULL;
	}

	(void)uhc_xfer_unref(transfer);
	k_sem_give(&intr_done_sem);

	return 0;
}

static int intr_write_cb(struct usb_device *const udev, struct uhc_transfer *const transfer)
{
	intr_xfer_err = transfer->err;

	if (transfer->buf != NULL) {
		usbh_xfer_buf_free(udev, transfer->buf);
		transfer->buf = NULL;
	}

	(void)uhc_xfer_unref(transfer);
	k_sem_give(&intr_done_sem);

	return 0;
}

/* ------------------------------------------------------------------ */
/*  Wait helpers                                                       */
/* ------------------------------------------------------------------ */

static int wait_bulk_done(void)
{
	int ret;

	ret = k_sem_take(&bulk_done_sem, K_SECONDS(1));
	if (ret != 0) {
		LOG_ERR("Bulk transfer timed out (%d)", ret);
		return ret;
	}

	if (bulk_xfer_err != 0) {
		LOG_ERR("Bulk transfer error %d", bulk_xfer_err);
		return bulk_xfer_err;
	}

	return 0;
}

static int wait_intr_done(void)
{
	int ret;

	ret = k_sem_take(&intr_done_sem, K_SECONDS(1));
	if (ret != 0) {
		LOG_ERR("Interrupt transfer timed out (%d)", ret);
		return ret;
	}

	if (intr_xfer_err != 0) {
		LOG_ERR("Interrupt transfer error %d", intr_xfer_err);
		return intr_xfer_err;
	}

	return 0;
}

static bool wait_vendor_connected(int32_t timeout_ms)
{
	int64_t deadline = k_uptime_get() + timeout_ms;

	while (k_uptime_get() < deadline) {
		if (vendor_is_connected()) {
			return true;
		}
		k_msleep(100);
	}

	return vendor_is_connected();
}

/* ------------------------------------------------------------------ */
/*  Step 1: GET_DEVICE_INFO  (Bulk OUT -> Bulk IN)                     */
/* ------------------------------------------------------------------ */

static int step_get_device_info(void)
{
	struct vendor_command cmd = {
		.id = VENDOR_CMD_GET_DEVICE_INFO,
		.payload_length = 0,
	};
	const struct vendor_response *rsp;
	const struct vendor_device_info *info;
	int ret;

	/* Send command */
	k_sem_reset(&bulk_done_sem);
	ret = vendor_bulk_write(VENDOR_BULK_EP_IDX, (const uint8_t *)&cmd, sizeof(cmd),
				bulk_write_cb, NULL);
	if (ret != 0) {
		LOG_ERR("GET_DEVICE_INFO: bulk write submit failed (%d)", ret);
		return ret;
	}

	ret = wait_bulk_done();
	if (ret != 0) {
		LOG_ERR("GET_DEVICE_INFO: bulk write failed (%d)", ret);
		return ret;
	}

	/* Wait for the device to process the command */
	ret = vendor_device_wait_bulk_out(K_SECONDS(1));
	if (ret != 0) {
		LOG_ERR("GET_DEVICE_INFO: device response not ready (%d)", ret);
		return ret;
	}

	/* Read response */
	memset(bulk_rx_buf, 0, sizeof(bulk_rx_buf));
	k_sem_reset(&bulk_done_sem);
	ret = vendor_bulk_read(VENDOR_BULK_EP_IDX, sizeof(bulk_rx_buf), bulk_read_cb, bulk_rx_buf);
	if (ret != 0) {
		LOG_ERR("GET_DEVICE_INFO: bulk read submit failed (%d)", ret);
		return ret;
	}

	ret = wait_bulk_done();
	if (ret != 0) {
		LOG_ERR("GET_DEVICE_INFO: bulk read failed (%d)", ret);
		return ret;
	}

	/* Validate response */
	if (bulk_xfer_len < sizeof(struct vendor_response)) {
		LOG_ERR("GET_DEVICE_INFO: response too short (%zu)", bulk_xfer_len);
		return -EIO;
	}

	rsp = (const struct vendor_response *)bulk_rx_buf;

	if (rsp->command_id != VENDOR_CMD_GET_DEVICE_INFO) {
		LOG_ERR("GET_DEVICE_INFO: unexpected command_id 0x%02x", rsp->command_id);
		return -EIO;
	}

	if (rsp->status != VENDOR_STATUS_OK) {
		LOG_ERR("GET_DEVICE_INFO: device returned status 0x%02x", rsp->status);
		return -EIO;
	}

	if (rsp->payload_length < sizeof(struct vendor_device_info) ||
	    rsp->payload_length > sizeof(rsp->payload)) {
		LOG_ERR("GET_DEVICE_INFO: invalid payload length (%u)", rsp->payload_length);
		return -EIO;
	}

	info = (const struct vendor_device_info *)rsp->payload;

	if (info->protocol_major != 1 || info->protocol_minor != 0) {
		LOG_ERR("GET_DEVICE_INFO: unexpected protocol version %u.%u", info->protocol_major,
			info->protocol_minor);
		return -EIO;
	}

	LOG_INF("Device info: protocol %u.%u, sensors %u", info->protocol_major,
		info->protocol_minor, info->sensor_count);

	return 0;
}

/* ------------------------------------------------------------------ */
/*  Step 2: START_MEASUREMENT  (Interrupt OUT)                         */
/* ------------------------------------------------------------------ */

static int step_start_measurement(void)
{
	struct vendor_command cmd = {
		.id = VENDOR_CMD_START_MEASUREMENT,
		.payload_length = 0,
	};
	int ret;

	k_sem_reset(&intr_done_sem);
	ret = vendor_intr_write(VENDOR_INTR_EP_IDX, (const uint8_t *)&cmd, sizeof(cmd),
				intr_write_cb, NULL);
	if (ret != 0) {
		LOG_ERR("START_MEASUREMENT: intr write submit failed (%d)", ret);
		return ret;
	}

	ret = wait_intr_done();
	if (ret != 0) {
		LOG_ERR("START_MEASUREMENT: intr write failed (%d)", ret);
		return ret;
	}

	/* Wait for device to process the Interrupt OUT frame */
	ret = vendor_device_wait_interrupt_out(K_SECONDS(1));
	if (ret != 0) {
		LOG_ERR("START_MEASUREMENT: device did not process frame (%d)", ret);
		return ret;
	}

	LOG_INF("Measurement started");

	return 0;
}

/* ------------------------------------------------------------------ */
/*  Step 3: Wait for DATA_READY event  (Interrupt IN)                  */
/* ------------------------------------------------------------------ */

static int step_wait_data_ready(void)
{
	const struct vendor_event *evt;
	int ret;

	memset(intr_rx_buf, 0, sizeof(intr_rx_buf));
	intr_rx_len = 0;
	intr_xfer_err = 0;

	k_sem_reset(&intr_done_sem);
	ret = vendor_intr_read(VENDOR_INTR_EP_IDX, sizeof(intr_rx_buf), intr_read_cb, NULL);
	if (ret != 0) {
		LOG_ERR("DATA_READY: intr read submit failed (%d)", ret);
		return ret;
	}

	ret = wait_intr_done();
	if (ret != 0) {
		LOG_ERR("DATA_READY: intr read failed (%d)", ret);
		return ret;
	}

	if (intr_rx_len < sizeof(struct vendor_event)) {
		LOG_ERR("DATA_READY: event too short (%zu)", intr_rx_len);
		return -EIO;
	}

	evt = (const struct vendor_event *)intr_rx_buf;

	if (evt->id != VENDOR_EVENT_DATA_READY) {
		LOG_ERR("DATA_READY: unexpected event id 0x%02x", evt->id);
		return -EIO;
	}

	if (evt->status != VENDOR_STATUS_OK) {
		LOG_ERR("DATA_READY: event status 0x%02x", evt->status);
		return -EIO;
	}

	LOG_INF("DATA_READY event received, sequence %u",
		(unsigned int)sys_le16_to_cpu(evt->sequence));

	return 0;
}

/* ------------------------------------------------------------------ */
/*  Step 4: READ_DATA  (Bulk OUT -> Bulk IN)                           */
/* ------------------------------------------------------------------ */

static int step_read_data(void)
{
	struct vendor_command cmd = {
		.id = VENDOR_CMD_READ_DATA,
		.payload_length = 0,
	};
	const struct vendor_response *rsp;
	const struct vendor_sensor_data *sensor;
	int16_t temperature_centi_c;
	uint16_t humidity_centi_percent;
	uint32_t sample_counter;
	int ret;

	/* Send command */
	k_sem_reset(&bulk_done_sem);
	ret = vendor_bulk_write(VENDOR_BULK_EP_IDX, (const uint8_t *)&cmd, sizeof(cmd),
				bulk_write_cb, NULL);
	if (ret != 0) {
		LOG_ERR("READ_DATA: bulk write submit failed (%d)", ret);
		return ret;
	}

	ret = wait_bulk_done();
	if (ret != 0) {
		LOG_ERR("READ_DATA: bulk write failed (%d)", ret);
		return ret;
	}

	/* Wait for the device to process the command */
	ret = vendor_device_wait_bulk_out(K_SECONDS(1));
	if (ret != 0) {
		LOG_ERR("READ_DATA: device response not ready (%d)", ret);
		return ret;
	}

	/* Read response */
	memset(bulk_rx_buf, 0, sizeof(bulk_rx_buf));
	k_sem_reset(&bulk_done_sem);
	ret = vendor_bulk_read(VENDOR_BULK_EP_IDX, sizeof(bulk_rx_buf), bulk_read_cb, bulk_rx_buf);
	if (ret != 0) {
		LOG_ERR("READ_DATA: bulk read submit failed (%d)", ret);
		return ret;
	}

	ret = wait_bulk_done();
	if (ret != 0) {
		LOG_ERR("READ_DATA: bulk read failed (%d)", ret);
		return ret;
	}

	/* Validate response */
	if (bulk_xfer_len < sizeof(struct vendor_response)) {
		LOG_ERR("READ_DATA: response too short (%zu)", bulk_xfer_len);
		return -EIO;
	}

	rsp = (const struct vendor_response *)bulk_rx_buf;

	if (rsp->command_id != VENDOR_CMD_READ_DATA) {
		LOG_ERR("READ_DATA: unexpected command_id 0x%02x", rsp->command_id);
		return -EIO;
	}

	if (rsp->status != VENDOR_STATUS_OK) {
		LOG_ERR("READ_DATA: device returned status 0x%02x", rsp->status);
		return -EIO;
	}

	if (rsp->payload_length < sizeof(struct vendor_sensor_data) ||
	    rsp->payload_length > sizeof(rsp->payload)) {
		LOG_ERR("READ_DATA: invalid payload length (%u)", rsp->payload_length);
		return -EIO;
	}

	sensor = (const struct vendor_sensor_data *)rsp->payload;
	temperature_centi_c = (int16_t)sys_le16_to_cpu((uint16_t)sensor->temperature_centi_c);
	humidity_centi_percent = sys_le16_to_cpu(sensor->humidity_centi_percent);
	sample_counter = sys_le32_to_cpu(sensor->sample_counter);

	if (temperature_centi_c != 2550) {
		LOG_ERR("READ_DATA: unexpected temperature %d", (int)temperature_centi_c);
		return -EIO;
	}

	if (humidity_centi_percent != 6000) {
		LOG_ERR("READ_DATA: unexpected humidity %u", (unsigned int)humidity_centi_percent);
		return -EIO;
	}

	/*
	 * Integer-only formatting: print temperature as "25.50 C" and
	 * humidity as "60.00 %" without enabling floating-point printf.
	 */
	LOG_INF("Sensor data: temperature %d.%02u C, humidity %u.%02u %%, sample %u",
		(int)(temperature_centi_c / 100), (unsigned int)(temperature_centi_c % 100),
		(unsigned int)(humidity_centi_percent / 100),
		(unsigned int)(humidity_centi_percent % 100), (unsigned int)sample_counter);

	return 0;
}

/* ------------------------------------------------------------------ */
/*  Top-level sample sequence                                          */
/* ------------------------------------------------------------------ */

static int run_vendor_sample(void)
{
	int ret;

	if (!wait_vendor_connected(2000)) {
		LOG_ERR("Vendor Host Class was not bound within 2 seconds");
		return -ETIMEDOUT;
	}

	/* Step 1 */
	ret = step_get_device_info();
	if (ret != 0) {
		return ret;
	}

	/* Step 2 */
	ret = step_start_measurement();
	if (ret != 0) {
		return ret;
	}

	/* Step 3 */
	ret = step_wait_data_ready();
	if (ret != 0) {
		return ret;
	}

	/* Step 4 */
	ret = step_read_data();
	if (ret != 0) {
		return ret;
	}

	LOG_INF("Vendor-specific sensor sample completed successfully");

	return 0;
}

/* ------------------------------------------------------------------ */
/*  main                                                               */
/* ------------------------------------------------------------------ */

int main(void)
{
	int ret;

	ret = usbh_init(uhs_ctx);
	if (ret != 0) {
		LOG_ERR("Failed to initialize USB host (%d)", ret);
		return ret;
	}

	ret = usbh_enable(uhs_ctx);
	if (ret != 0) {
		LOG_ERR("Failed to enable USB host (%d)", ret);
		goto shutdown_host;
	}

	ret = uhc_bus_reset(uhs_ctx->dev);
	if (ret != 0) {
		LOG_ERR("Failed to signal bus reset (%d)", ret);
		goto disable_host;
	}

	ret = uhc_bus_resume(uhs_ctx->dev);
	if (ret != 0) {
		LOG_ERR("Failed to signal bus resume (%d)", ret);
		goto disable_host;
	}

	ret = uhc_sof_enable(uhs_ctx->dev);
	if (ret != 0) {
		LOG_ERR("Failed to enable SoF generator (%d)", ret);
		goto disable_host;
	}

	LOG_INF("Host controller enabled");

	ret = vendor_device_enable();
	if (ret != 0) {
		LOG_ERR("Failed to initialize and enable vendor device (%d)", ret);
		goto disable_host;
	}

	LOG_INF("Vendor device enabled");

	ret = run_vendor_sample();
	if (ret != 0) {
		LOG_ERR("Vendor sample failed (%d)", ret);
	}

	(void)vendor_device_disable();

disable_host:
	(void)usbh_disable(uhs_ctx);

shutdown_host:
	(void)usbh_shutdown(uhs_ctx);

	LOG_INF("Host controller disabled");

	return ret;
}
