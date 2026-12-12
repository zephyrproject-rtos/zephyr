/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/dfu/nxp_sb.h>

#define LOG_LEVEL LOG_LEVEL_INF
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(nxp_sb_svr);

#ifdef CONFIG_MCUMGR_TRANSPORT_BT

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/mgmt/mcumgr/transport/smp_bt.h>

/* A host finds the device by the SMP GATT service it advertises; the name goes in
 * the scan response so a scan shows it as CONFIG_BT_DEVICE_NAME (set in bt.conf).
 */
static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, SMP_BT_SVC_UUID_VAL),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static struct k_work advertise_work;

static void advertise(struct k_work *work)
{
	int rc = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	if (rc != 0) {
		LOG_ERR("Advertising failed to start: %d", rc);
		return;
	}

	LOG_INF("Advertising for SMP over Bluetooth");
}

/* Every smpmgr command is a connection of its own, so advertising has to come back
 * up when a host hangs up: without this only the first command would get through.
 */
static void conn_recycled(void)
{
	k_work_submit(&advertise_work);
}

BT_CONN_CB_DEFINE(smp_conn_callbacks) = {
	.recycled = conn_recycled,
};

static void bt_ready(int err)
{
	if (err != 0) {
		LOG_ERR("Bluetooth failed to initialise: %d", err);
		return;
	}

	k_work_submit(&advertise_work);
}

static void start_smp_advertising(void)
{
	k_work_init(&advertise_work, advertise);

	int rc = bt_enable(bt_ready);

	if (rc != 0) {
		LOG_ERR("Bluetooth enable failed: %d", rc);
	}
}

#else /* !CONFIG_MCUMGR_TRANSPORT_BT */

static void start_smp_advertising(void)
{
}

#endif /* CONFIG_MCUMGR_TRANSPORT_BT */

static void report_update_result(void)
{
	enum nxp_sb_result res = NXP_SB_RESULT_NONE;
	int rc = nxp_sb_get_result(&res);

	if (rc != 0) {
		LOG_WRN("Cannot read the boot loader update result: %d", rc);
		return;
	}

	/* The boot loader backend reports the outcome of a container the boot
	 * loader ran during this boot, and of that one attempt only: it keeps a
	 * rejected container from being run again after every reset.
	 */
	switch (res) {
	case NXP_SB_RESULT_NONE:
		LOG_INF("No update was applied during this boot");
		break;
	case NXP_SB_RESULT_SUCCESS:
		LOG_INF("Update applied by the boot loader succeeded");
		break;
	case NXP_SB_RESULT_FAILURE:
		LOG_ERR("Update applied by the boot loader failed; stage a new container, the "
			"rejected one is not attempted again");
		break;
	default:
		LOG_WRN("Update result the boot loader backend cannot interpret: %s",
			nxp_sb_result_name(res));
		break;
	}
}

static void report_staging_area(void)
{
	struct nxp_sb_status st;
	int rc = nxp_sb_get_status(&st);

	if (rc != 0) {
		LOG_ERR("Cannot read staging status: %d", rc);
		return;
	}

	LOG_INF("Staging area: %u bytes, write block %u, erase block %u", st.capacity,
		st.write_block, st.erase_block);
	LOG_INF("Container format: %s", st.fmt);
	LOG_INF("Boot loader: %s", st.boot);
}

int main(void)
{
	/* The application never applies the update itself: the boot loader runs the
	 * staged container. What is left to the application is the reset that makes
	 * that happen (nothing in the staging subsystem resets on its own, so an
	 * application calls sys_reboot() once it has finished its own work, or
	 * leaves the reset to a host or an operator as this sample does) and what
	 * to make of the outcome, reported at boot.
	 */
	report_update_result();
	report_staging_area();
	start_smp_advertising();

	LOG_INF("Waiting for SMP requests; use the nxp_sb shell or the SMP nxp-sb group");

	return 0;
}
