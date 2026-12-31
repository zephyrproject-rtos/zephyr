/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 * Copyright (c) 2026 Silicon Laboratories Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "bstests.h"
#include "bs_bt_utils.h"

extern void central(void);
extern void central_reserved_bit(void);
extern void central_encrypt(void);
extern void peripheral(void);
extern void central_reboot_subscribe_bond(void);
extern void central_reboot_resubscribe(void);
extern void peripheral_reboot_bond(void);
extern void peripheral_reboot_indicate(void);
extern void server_unconfirmed_indicate(void);
extern void client_unconfirmed_indicate(void);
extern void server_unconfirmed_restore(void);
extern void client_unconfirmed_restore(void);
extern void server_keep_drop(void);
extern void client_keep_drop(void);
extern void server_keep_no_request(void);
extern void client_keep_no_request(void);
extern void server_keep_no_request_unbonded(void);
extern void client_keep_no_request_unbonded(void);
extern void server_keep_restore(void);
extern void client_keep_restore(void);
extern void server_disabled(void);
extern void server_disabled_preset_id(void);
extern void server_disabled_change_before(void);
extern void client_disabled(void);

static const struct bst_test_instance test_to_add[] = {
	{
		.test_id = "central",
		.test_main_f = central,
	},
	{
		.test_id = "peripheral",
		.test_main_f = peripheral,
	},
	{
		.test_id = "central_reserved_bit",
		.test_descr = "Same as central, subscribing to Service Changed with a Reserved "
			      "bit set.",
		.test_main_f = central_reserved_bit,
	},
	{
		.test_id = "central_encrypt",
		.test_descr = "Same as central, encrypting the link at reconnection. The "
			      "Service Changed range must be indicated only once.",
		.test_main_f = central_encrypt,
	},
	{
		.test_id = "central_reboot_subscribe_bond",
		.test_descr = "Subscribe to Service Changed, then bond and disconnect. The bond "
			      "and the Service Changed configuration must survive a reboot.",
		.test_main_f = central_reboot_subscribe_bond,
	},
	{
		.test_id = "central_reboot_resubscribe",
		.test_descr = "After a reboot, re-arm the subscription from bond data, reconnect "
			      "and expect a Service Changed indication for a database change made "
			      "while disconnected.",
		.test_main_f = central_reboot_resubscribe,
	},
	{
		.test_id = "peripheral_reboot_bond",
		.test_descr = "Accept a connection from a client that subscribes to Service "
			      "Changed before bonding, persisting the bond and the Service "
			      "Changed configuration.",
		.test_main_f = peripheral_reboot_bond,
	},
	{
		.test_id = "peripheral_reboot_indicate",
		.test_descr = "After a reboot, change the database while the bonded client is "
			      "disconnected, then advertise so it can reconnect and receive the "
			      "Service Changed indication.",
		.test_main_f = peripheral_reboot_indicate,
	},
	{
		.test_id = "server_unconfirmed_indicate",
		.test_descr = "Drop the link right after the Service Changed indication for a "
			      "new service is sent.",
		.test_main_f = server_unconfirmed_indicate,
	},
	{
		.test_id = "client_unconfirmed_indicate",
		.test_descr = "With robust caching, stay change-unaware until a Service Changed "
			      "indication is confirmed.",
		.test_main_f = client_unconfirmed_indicate,
	},
	{
		.test_id = "server_unconfirmed_restore",
		.test_descr = "Drop the link right after the restored Service Changed indication "
			      "is sent.",
		.test_main_f = server_unconfirmed_restore,
	},
	{
		.test_id = "client_unconfirmed_restore",
		.test_descr = "With robust caching, stay change-unaware until the restored "
			      "Service Changed indication is confirmed.",
		.test_main_f = client_unconfirmed_restore,
	},
	{
		.test_id = "server_keep_drop",
		.test_descr = "Drop the link right after the Service Changed indication for a new "
			      "service is sent.",
		.test_main_f = server_keep_drop,
	},
	{
		.test_id = "client_keep_drop",
		.test_descr = "Without robust caching, get the full range at the next connection, "
			      "once.",
		.test_main_f = client_keep_drop,
	},
	{
		.test_id = "server_keep_no_request",
		.test_descr = "Fail to send the Service Changed indication, as all ATT requests "
			      "are busy.",
		.test_main_f = server_keep_no_request,
	},
	{
		.test_id = "client_keep_no_request",
		.test_descr = "Write the Service Changed CCC again, then get the range at the next "
			      "connection.",
		.test_main_f = client_keep_no_request,
	},
	{
		.test_id = "server_keep_no_request_unbonded",
		.test_descr = "The same with a client that does not bond. Store no setting for it.",
		.test_main_f = server_keep_no_request_unbonded,
	},
	{
		.test_id = "client_keep_no_request_unbonded",
		.test_descr = "Pair without bonding, and get the range when the link is encrypted.",
		.test_main_f = client_keep_no_request_unbonded,
	},
	{
		.test_id = "server_keep_restore",
		.test_descr = "Change the database while the restored Service Changed indication "
			      "waits for its confirmation.",
		.test_main_f = server_keep_restore,
	},
	{
		.test_id = "client_keep_restore",
		.test_descr = "Hold the confirmation of the restored range, and get the new "
			      "change at the next connection.",
		.test_main_f = client_keep_restore,
	},
	{
		.test_id = "server_disabled",
		.test_descr = "Change the database while Bluetooth is disabled.",
		.test_main_f = server_disabled,
	},
	{
		.test_id = "server_disabled_preset_id",
		.test_descr = "Change the database while Bluetooth is disabled, and enable it "
			      "with its identity before loading the settings.",
		.test_main_f = server_disabled_preset_id,
	},
	{
		.test_id = "server_disabled_change_before",
		.test_descr = "Change the database just before disabling Bluetooth, and enable "
			      "it with its identity before loading the settings.",
		.test_main_f = server_disabled_change_before,
	},
	{
		.test_id = "client_disabled",
		.test_descr = "Get the change once the server is enabled again.",
		.test_main_f = client_disabled,
	},
	BSTEST_END_MARKER,
};

static struct bst_test_list *install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_to_add);
};

bst_test_install_t test_installers[] = {install, NULL};

int main(void)
{
	bst_main();
	return 0;
}
