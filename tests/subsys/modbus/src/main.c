/*
 * Copyright (c) 2020 PHYTEC Messtechnik GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_modbus.h"

ZTEST(modbus, test_setup_low_none)
{
	test_server_setup_low_none();
	test_client_setup_low_none();
	test_coil_wr_rd();
	test_di_rd();
	test_input_reg();
	test_holding_reg();
	test_diagnostic();
	test_client_disable();
	test_server_disable();
}

ZTEST(modbus, test_setup_low_odd)
{
	test_server_setup_low_odd();
	test_client_setup_low_odd();
	test_coil_wr_rd();
	test_di_rd();
	test_input_reg();
	test_holding_reg();
	test_diagnostic();
	test_client_disable();
	test_server_disable();
}

ZTEST(modbus, test_setup_high_even)
{
	test_server_setup_high_even();
	test_client_setup_high_even();
	test_coil_wr_rd();
	test_di_rd();
	test_input_reg();
	test_holding_reg();
	test_diagnostic();
	test_client_disable();
	test_server_disable();
}

ZTEST(modbus, test_setup_ascii)
{
	test_server_setup_ascii();
	test_client_setup_ascii();
	test_coil_wr_rd();
	test_di_rd();
	test_input_reg();
	test_holding_reg();
	test_diagnostic();
	test_client_disable();
	test_server_disable();
}

ZTEST(modbus, test_setup_raw)
{
	test_server_setup_raw();
	test_client_setup_raw();
	test_coil_wr_rd();
	test_di_rd();
	test_input_reg();
	test_holding_reg();
	test_diagnostic();
	test_client_disable();
	test_server_disable();
}

ZTEST(modbus, test_ascii_server_oversized_response)
{
	test_ascii_server_oversized_response();
}

ZTEST(modbus, test_ascii_gateway_oversized_adu)
{
	test_ascii_gateway_oversized_adu();
}

#if !defined(CONFIG_MODBUS_FP_EXTENSIONS)
ZTEST(modbus, test_fc03_read_at_uint16_max)
{
	uint16_t regs[2];
	int err;

	test_server_setup_low_none();
	test_client_setup_low_none();

	err = modbus_read_holding_regs(test_get_client_iface(), MB_TEST_NODE_ADDR,
				       UINT16_MAX, regs, 1);
	zassert_equal(err, 0, "FC03 read at 0xffff failed");
	zassert_equal(regs[0], UINT16_MAX, "FC03 returned wrong register value");

	err = modbus_read_holding_regs(test_get_client_iface(), MB_TEST_NODE_ADDR,
				       UINT16_MAX - 1, regs, ARRAY_SIZE(regs));
	zassert_equal(err, 0, "FC03 read crossing 0xffff failed");
	zassert_equal(regs[0], UINT16_MAX - 1, "FC03 returned wrong first value");
	zassert_equal(regs[1], UINT16_MAX, "FC03 returned wrong second value");

	test_client_disable();
	test_server_disable();
}

ZTEST(modbus, test_fc04_read_at_uint16_max)
{
	uint16_t regs[2];
	int err;

	test_server_setup_low_none();
	test_client_setup_low_none();

	err = modbus_read_input_regs(test_get_client_iface(), MB_TEST_NODE_ADDR,
				     UINT16_MAX, regs, 1);
	zassert_equal(err, 0, "FC04 read at 0xffff failed");
	zassert_equal(regs[0], UINT16_MAX, "FC04 returned wrong register value");

	err = modbus_read_input_regs(test_get_client_iface(), MB_TEST_NODE_ADDR,
				     UINT16_MAX - 1, regs, ARRAY_SIZE(regs));
	zassert_equal(err, 0, "FC04 read crossing 0xffff failed");
	zassert_equal(regs[0], UINT16_MAX - 1, "FC04 returned wrong first value");
	zassert_equal(regs[1], UINT16_MAX, "FC04 returned wrong second value");

	test_client_disable();
	test_server_disable();
}
#endif

ZTEST_SUITE(modbus, NULL, NULL, NULL, NULL, NULL);
