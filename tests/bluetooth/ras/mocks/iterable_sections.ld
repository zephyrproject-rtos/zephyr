/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The unit_testing platform has no Zephyr linker script. Provide the start and end symbols of the
 * iterable sections that the RAS sources and tests walk with STRUCT_SECTION_FOREACH.
 */

SECTIONS
{
	.data.bt_conn_cb_area : ALIGN(8)
	{
		_bt_conn_cb_list_start = .;
		KEEP(*(SORT_BY_NAME(._bt_conn_cb.static.*)))
		_bt_conn_cb_list_end = .;
	}
	.data.bt_gatt_service_static_area : ALIGN(8)
	{
		_bt_gatt_service_static_list_start = .;
		KEEP(*(SORT_BY_NAME(._bt_gatt_service_static.static.*)))
		_bt_gatt_service_static_list_end = .;
	}
}
INSERT AFTER .data;
