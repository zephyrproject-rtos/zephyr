/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci_types.h>

#include "ll.h"

#include "bstests.h"
#include "babblekit/testcase.h"

#define HANDLE         0x00U
#define ADV_INTERVAL   0x20U /* 20 ms */
#define OWN_ADDR_TYPE  BT_HCI_OWN_ADDR_RANDOM
#define PEER_ADDR_TYPE BT_HCI_OWN_ADDR_RANDOM
#define ADV_CHAN_MAP   0x07U
#define FILTER_POLICY  0x00U

static uint8_t adv_params_set(uint16_t evt_prop, uint8_t adv_type, uint16_t interval)
{
	static const uint8_t peer_addr[BT_ADDR_SIZE] = {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0xc0U};

#if defined(CONFIG_BT_CTLR_ADV_EXT)
	return ll_adv_params_set(HANDLE, evt_prop, interval, adv_type, OWN_ADDR_TYPE,
				 PEER_ADDR_TYPE, peer_addr, ADV_CHAN_MAP, FILTER_POLICY, NULL,
				 BIT(0), 0U, BIT(0), 0U, 0U);
#else /* !CONFIG_BT_CTLR_ADV_EXT */
	ARG_UNUSED(evt_prop);

	return ll_adv_params_set(interval, adv_type, OWN_ADDR_TYPE, PEER_ADDR_TYPE, peer_addr,
				 ADV_CHAN_MAP, FILTER_POLICY);
#endif /* !CONFIG_BT_CTLR_ADV_EXT */
}

static void test_adv_hdcd_unsupported(void)
{
	uint8_t status;
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		TEST_FAIL("Bluetooth init failed (err %d)", err);
	}

	/* High duty cycle directed advertising needs the Peripheral role */
	status = adv_params_set(0U, BT_HCI_ADV_DIRECT_IND, 0U);
	if (status != BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL) {
		TEST_FAIL("High duty cycle directed advertising: status 0x%02x", status);
	}

#if defined(CONFIG_BT_CTLR_ADV_EXT)
	/* The same with the extended command and legacy event properties */
	status = adv_params_set(BT_HCI_LE_ADV_PROP_LEGACY | BT_HCI_LE_ADV_PROP_CONN |
				BT_HCI_LE_ADV_PROP_DIRECT | BT_HCI_LE_ADV_PROP_HI_DC_CONN,
				0x07U /* extended advertising parameters */, ADV_INTERVAL);
	if (status != BT_HCI_ERR_INVALID_PARAM) {
		TEST_FAIL("High duty cycle directed legacy event properties: status 0x%02x",
			  status);
	}
#endif /* CONFIG_BT_CTLR_ADV_EXT */

	/* Low duty cycle directed advertising has an interval and is accepted */
	status = adv_params_set(0U, BT_HCI_ADV_DIRECT_IND_LOW_DUTY, ADV_INTERVAL);
	if (status != BT_HCI_ERR_SUCCESS) {
		TEST_FAIL("Low duty cycle directed advertising: status 0x%02x", status);
	}

	TEST_PASS("High duty cycle directed advertising refused without the Peripheral role");
}

static struct bst_test_list *test_broadcaster_install(struct bst_test_list *tests)
{
	static const struct bst_test_instance test_def[] = {
		{
			.test_id = "adv_hdcd_unsupported",
			.test_descr = "High duty cycle directed adv. without Peripheral role",
			.test_main_f = test_adv_hdcd_unsupported,
		},
		BSTEST_END_MARKER,
	};

	return bst_add_tests(tests, test_def);
}

bst_test_install_t test_installers[] = {
	test_broadcaster_install,
	NULL,
};

int main(void)
{
	bst_main();
	return 0;
}
