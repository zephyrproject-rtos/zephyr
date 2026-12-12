/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/ztest.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usb_ch9.h>

#define UAC2_REQUEST_CUR         0x01
#define UAC2_CS_SAM_FREQ_CONTROL 0x01

static struct usbd_class_data *get_uac2_class_data(void)
{
	STRUCT_SECTION_FOREACH_ALTERNATE(usbd_class_fs, usbd_class_node, c_nd) {
		if (strcmp(c_nd->c_data->name, "uac2_0") == 0) {
			return c_nd->c_data;
		}
	}

	return NULL;
}

/* Entity ID 0 addresses the AudioControl interface itself, not an entity */
ZTEST(uac2_control, test_get_cur_entity_id_zero)
{
	struct usbd_class_data *c_data = get_uac2_class_data();
	struct usb_setup_packet setup = {
		.bmRequestType = 0xA1,
		.bRequest = UAC2_REQUEST_CUR,
		.wValue = UAC2_CS_SAM_FREQ_CONTROL << 8,
		.wIndex = 0,
		.wLength = 4,
	};

	zassert_not_null(c_data);
	zassert_is_null(c_data->api->control_to_host(c_data, &setup));
}

ZTEST_SUITE(uac2_control, NULL, NULL, NULL, NULL, NULL);
