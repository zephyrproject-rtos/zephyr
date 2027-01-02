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

extern void server_aware_live(void);
extern void client_aware_live(void);
extern void server_aware_fail(void);
extern void client_aware_fail(void);
extern void server_aware_restore(void);
extern void client_aware_restore(void);
extern void server_aware_two(void);
extern void client_aware_two_hold(void);
extern void client_aware_two_fast(void);
extern void server_aware_stale(void);
extern void client_aware_stale_1(void);
extern void client_aware_stale_2(void);
extern void server_aware_boot_1(void);
extern void client_aware_boot_1(void);
extern void server_aware_boot_mismatch(void);
extern void client_aware_boot_mismatch(void);
extern void server_aware_boot_match(void);
extern void client_aware_boot_match(void);
extern void server_aware_boot_fast(void);
extern void client_aware_boot_fast(void);
extern void server_aware_boot_fast_early(void);
extern void client_aware_boot_fast_early(void);
extern void server_aware_missing_1(void);
extern void server_aware_missing(void);
extern void client_aware_missing(void);
extern void server_aware_missing_pending(void);
extern void client_aware_missing_pending(void);
extern void server_aware_encrypt_pending(void);
extern void client_aware_encrypt_pending(void);
extern void server_aware_encrypt_held(void);
extern void client_aware_encrypt_held(void);
extern void server_aware_encrypt_reserved(void);
extern void client_aware_encrypt_reserved(void);
extern void server_aware_encrypt_unconfirmed(void);
extern void client_aware_encrypt_unconfirmed(void);
extern void server_aware_eatt(void);
extern void client_aware_eatt(void);
extern void server_aware_encrypt(void);
extern void client_aware_encrypt(void);
extern void server_aware_encrypt_fail(void);
extern void client_aware_encrypt_fail(void);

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
	{
		.test_id = "server_aware_live",
		.test_descr = "Change the database again before the first change is confirmed.",
		.test_main_f = server_aware_live,
	},
	{
		.test_id = "client_aware_live",
		.test_descr = "Hold the confirmation of the first change.",
		.test_main_f = client_aware_live,
	},
	{
		.test_id = "server_aware_fail",
		.test_descr = "Fail to indicate a change, then indicate a later one.",
		.test_main_f = server_aware_fail,
	},
	{
		.test_id = "client_aware_fail",
		.test_descr = "Confirm the indication of the later change.",
		.test_main_f = client_aware_fail,
	},
	{
		.test_id = "server_aware_restore",
		.test_descr = "Fail to indicate a change while the restored indication waits.",
		.test_main_f = server_aware_restore,
	},
	{
		.test_id = "client_aware_restore",
		.test_descr = "Hold the confirmation of the restored range.",
		.test_main_f = client_aware_restore,
	},
	{
		.test_id = "server_aware_two",
		.test_descr = "Change the database while one of two clients holds a confirmation.",
		.test_main_f = server_aware_two,
	},
	{
		.test_id = "client_aware_two_hold",
		.test_descr = "Confirm the first change after the second is queued.",
		.test_main_f = client_aware_two_hold,
	},
	{
		.test_id = "client_aware_two_fast",
		.test_descr = "Confirm each indication at once, without bonding.",
		.test_main_f = client_aware_two_fast,
	},
	{
		.test_id = "server_aware_stale",
		.test_descr = "Change the database while the previous change waits for a client.",
		.test_main_f = server_aware_stale,
	},
	{
		.test_id = "client_aware_stale_1",
		.test_descr = "Confirm the first change late.",
		.test_main_f = client_aware_stale_1,
	},
	{
		.test_id = "client_aware_stale_2",
		.test_descr = "Confirm the first change at once, hold the second.",
		.test_main_f = client_aware_stale_2,
	},
	{
		.test_id = "server_aware_boot_1",
		.test_descr = "First boot: bond a robust caching client, then change the database.",
		.test_main_f = server_aware_boot_1,
	},
	{
		.test_id = "client_aware_boot_1",
		.test_descr = "First boot: bond with robust caching.",
		.test_main_f = client_aware_boot_1,
	},
	{
		.test_id = "server_aware_boot_mismatch",
		.test_descr = "Second boot with another database: indicate the full range.",
		.test_main_f = server_aware_boot_mismatch,
	},
	{
		.test_id = "client_aware_boot_mismatch",
		.test_descr = "Hold the confirmation of the full range.",
		.test_main_f = client_aware_boot_mismatch,
	},
	{
		.test_id = "server_aware_boot_match",
		.test_descr = "Second boot with the same database: indicate the saved range.",
		.test_main_f = server_aware_boot_match,
	},
	{
		.test_id = "client_aware_boot_match",
		.test_descr = "Hold the confirmation of the saved range.",
		.test_main_f = client_aware_boot_match,
	},
	{
		.test_id = "server_aware_boot_fast",
		.test_descr = "Second boot, another database: connect before the full "
			      "range is sent.",
		.test_main_f = server_aware_boot_fast,
	},
	{
		.test_id = "client_aware_boot_fast",
		.test_descr = "Confirm the saved range, then the full range queued behind it.",
		.test_main_f = client_aware_boot_fast,
	},
	{
		.test_id = "server_aware_boot_fast_early",
		.test_descr = "As server_aware_boot_fast, the client confirms A before "
			      "the full range is sent.",
		.test_main_f = server_aware_boot_fast_early,
	},
	{
		.test_id = "client_aware_boot_fast_early",
		.test_descr = "Client of server_aware_boot_fast_early.",
		.test_main_f = client_aware_boot_fast_early,
	},
	{
		.test_id = "server_aware_missing_1",
		.test_descr = "Bond the client, then delete its saved range from the settings.",
		.test_main_f = server_aware_missing_1,
	},
	{
		.test_id = "server_aware_missing",
		.test_descr = "Send the full range to a change-unaware client with no "
			      "Service Changed entry when it encrypts.",
		.test_main_f = server_aware_missing,
	},
	{
		.test_id = "client_aware_missing",
		.test_descr = "Encrypt while change-unaware with no Service Changed entry.",
		.test_main_f = client_aware_missing,
	},
	{
		.test_id = "server_aware_missing_pending",
		.test_descr = "Queue the full range at encryption behind a held indication "
			      "for a client with no Service Changed entry.",
		.test_main_f = server_aware_missing_pending,
	},
	{
		.test_id = "client_aware_missing_pending",
		.test_descr = "Hold an indication while encrypting with no Service Changed "
			      "entry.",
		.test_main_f = client_aware_missing_pending,
	},
	{
		.test_id = "server_aware_encrypt_pending",
		.test_descr = "Queue no full range at encryption behind a held indication "
			      "that covers the database.",
		.test_main_f = server_aware_encrypt_pending,
	},
	{
		.test_id = "client_aware_encrypt_pending",
		.test_descr = "Hold the indication of a change while encrypting.",
		.test_main_f = client_aware_encrypt_pending,
	},
	{
		.test_id = "server_aware_encrypt_held",
		.test_descr = "Send the full range at encryption while a change is held back "
			      "from dispatch.",
		.test_main_f = server_aware_encrypt_held,
	},
	{
		.test_id = "client_aware_encrypt_held",
		.test_descr = "Encrypt while a change is held back.",
		.test_main_f = client_aware_encrypt_held,
	},
	{
		.test_id = "server_aware_encrypt_reserved",
		.test_descr = "Send no Service Changed at encryption to a client with only a "
			      "Reserved CCC bit.",
		.test_main_f = server_aware_encrypt_reserved,
	},
	{
		.test_id = "client_aware_encrypt_reserved",
		.test_descr = "Set a Reserved bit only in the Service Changed CCC.",
		.test_main_f = client_aware_encrypt_reserved,
	},
#if defined(CONFIG_BT_EATT)
	{
		.test_id = "server_aware_eatt",
		.test_descr = "Lose an indication with its EATT bearer.",
		.test_main_f = server_aware_eatt,
	},
	{
		.test_id = "client_aware_eatt",
		.test_descr = "Close the EATT bearer of a held indication.",
		.test_main_f = client_aware_eatt,
	},
	{
		.test_id = "server_aware_encrypt",
		.test_descr = "Send the full range to a change-unaware client with no range "
			      "saved when it encrypts.",
		.test_main_f = server_aware_encrypt,
	},
	{
		.test_id = "client_aware_encrypt",
		.test_descr = "Encrypt while change-unaware with no range saved.",
		.test_main_f = client_aware_encrypt,
	},
	{
		.test_id = "server_aware_encrypt_fail",
		.test_descr = "Keep the full range that cannot be sent at encryption.",
		.test_main_f = server_aware_encrypt_fail,
	},
	{
		.test_id = "client_aware_encrypt_fail",
		.test_descr = "Get the full range kept at encryption on the next connection.",
		.test_main_f = client_aware_encrypt_fail,
	},
	{
		.test_id = "server_aware_encrypt_unconfirmed",
		.test_descr = "Keep the full range that is not confirmed.",
		.test_main_f = server_aware_encrypt_unconfirmed,
	},
	{
		.test_id = "client_aware_encrypt_unconfirmed",
		.test_descr = "Disconnect without confirming the full range.",
		.test_main_f = client_aware_encrypt_unconfirmed,
	},
#endif /* CONFIG_BT_EATT */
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
