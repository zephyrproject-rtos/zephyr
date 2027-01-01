/* main.c - Bluetooth Cycling Power Service app main entry point */

/*
 * Copyright (c) 2026 Francesco Trolese
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/byteorder.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/services/bas.h>
#include <zephyr/bluetooth/uuid.h>

/* Sensor Location */
#define CPS_LOC_LEFT_CRANK 0x05

/* Cycling Power Feature */
#define CPS_FEAT_CRANK_REV BIT(3)

/* Cycling Power Measurement Flags */
#define CPS_CRANK_REV_DATA_PRESENT BIT(5)

/* Simulated rider */
#define SIM_POWER_MIN_W     180
#define SIM_POWER_MAX_W     220
#define SIM_POWER_STEP_W    5
#define SIM_CRANK_PERIOD_MS 667 /* About 90 rpm */

struct cps_measurement {
	uint16_t flags;
	int16_t power;             /* Instantaneous Power, in watts */
	uint16_t crank_revs;       /* Cumulative Crank Revolutions */
	uint16_t crank_event_time; /* Last Crank Event Time, in 1/1024 s */
} __packed;

static ssize_t read_feature(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			    uint16_t len, uint16_t offset)
{
	uint32_t feature = sys_cpu_to_le32(CPS_FEAT_CRANK_REV);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &feature, sizeof(feature));
}

static ssize_t read_location(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			     uint16_t len, uint16_t offset)
{
	uint8_t location = CPS_LOC_LEFT_CRANK;

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &location, sizeof(location));
}

static void measurement_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	printk("Power notifications %s\n", value == BT_GATT_CCC_NOTIFY ? "enabled" : "disabled");
}

/* Cycling Power Service declaration */
BT_GATT_SERVICE_DEFINE(cps_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_CPS),
	BT_GATT_CHARACTERISTIC(BT_UUID_GATT_CPS_CPM, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(measurement_ccc_cfg_changed,
		    BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_GATT_CPS_CPF, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_feature, NULL, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_SENSOR_LOCATION, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ, read_location, NULL, NULL),
);

static int measurement_notify(int16_t power, uint16_t crank_revs, uint16_t crank_event_time)
{
	struct cps_measurement meas = {
		.flags = sys_cpu_to_le16(CPS_CRANK_REV_DATA_PRESENT),
		.power = sys_cpu_to_le16(power),
		.crank_revs = sys_cpu_to_le16(crank_revs),
		.crank_event_time = sys_cpu_to_le16(crank_event_time),
	};

	return bt_gatt_notify(NULL, &cps_svc.attrs[1], &meas, sizeof(meas));
}

static void cps_simulation(void)
{
	static int16_t power = SIM_POWER_MIN_W;
	static int16_t step = SIM_POWER_STEP_W;
	static int64_t crank_event_ms;
	static uint16_t crank_revs;
	int64_t now = k_uptime_get();
	int err;

	/* Account for every crank revolution completed since the last call */
	while (crank_event_ms + SIM_CRANK_PERIOD_MS <= now) {
		crank_event_ms += SIM_CRANK_PERIOD_MS;
		crank_revs++;
	}

	/* The event time is truncated to 16 bits, so it rolls over every 64 seconds */
	err = measurement_notify(power, crank_revs,
				 (uint16_t)(crank_event_ms * 1024 / MSEC_PER_SEC));
	if (err && err != -ENOTCONN) {
		printk("Failed to notify measurement (err %d)\n", err);
	}

	power += step;
	if (power >= SIM_POWER_MAX_W || power <= SIM_POWER_MIN_W) {
		step = -step;
	}
}

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(BT_UUID_CPS_VAL),
		      BT_UUID_16_ENCODE(BT_UUID_BAS_VAL), BT_UUID_16_ENCODE(BT_UUID_DIS_VAL)),
	BT_DATA_BYTES(BT_DATA_GAP_APPEARANCE, BT_BYTES_LIST_LE16(CONFIG_BT_DEVICE_APPEARANCE)),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static void advertise(struct k_work *work)
{
	int err;

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
	if (err) {
		printk("Advertising failed to start (err %d)\n", err);
		return;
	}

	printk("Advertising successfully started\n");
}

static K_WORK_DEFINE(advertise_work, advertise);

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err) {
		printk("Connection failed, err 0x%02x %s\n", err, bt_hci_err_to_str(err));
	} else {
		printk("Connected\n");
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	printk("Disconnected, reason 0x%02x %s\n", reason, bt_hci_err_to_str(reason));
}

static void recycled(void)
{
	/* The connection object is free again, so let the next client connect */
	k_work_submit(&advertise_work);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled,
};

static void bas_notify(void)
{
	uint8_t battery_level = bt_bas_get_battery_level();

	battery_level--;

	if (!battery_level) {
		battery_level = 100U;
	}

	bt_bas_set_battery_level(battery_level);
}

int main(void)
{
	int err;

	err = bt_enable(NULL);
	if (err) {
		printk("Bluetooth init failed (err %d)\n", err);
		return 0;
	}

	printk("Bluetooth initialized\n");

	k_work_submit(&advertise_work);

	while (1) {
		k_sleep(K_SECONDS(1));

		/* Cycling power simulation */
		cps_simulation();

		/* Battery level simulation */
		bas_notify();
	}

	return 0;
}
