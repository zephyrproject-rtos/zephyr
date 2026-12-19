/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/pmbus.h>
#include <zephyr/drivers/smbus.h>
#include <zephyr/ztest.h>

#include "fake_pmbus_dev.h"

#define FAKE_ADDR DT_PHA_BY_IDX(DT_NODELABEL(i2c_pmbus), forwards, 0, addr)

static const struct device *const pmbus = DEVICE_DT_GET(DT_NODELABEL(pmbus0));
static const struct device *const smbus = DEVICE_DT_GET(DT_NODELABEL(smbus0));

/* Written by the tests, which run in user mode when it is enabled */
ZTEST_BMEM static struct fake_pmbus_dev fake;

ZTEST_USER(pmbus_controller, test_no_page)
{
	uint16_t word;

	fake.regs[0][PMBUS_READ_VIN] = 0x1234;
	zassert_ok(pmbus_read_word(pmbus, FAKE_ADDR, PMBUS_PAGE_NONE, PMBUS_READ_VIN, &word));
	zassert_equal(word, 0x1234);
	zassert_equal(fake.page_writes, 0);
}

ZTEST_USER(pmbus_controller, test_page)
{
	uint16_t word;

	fake.regs[0][PMBUS_READ_VOUT] = 0x1111;
	fake.regs[1][PMBUS_READ_VOUT] = 0x2222;

	zassert_ok(pmbus_read_word(pmbus, FAKE_ADDR, 1, PMBUS_READ_VOUT, &word));
	zassert_equal(word, 0x2222);
	zassert_ok(pmbus_read_word(pmbus, FAKE_ADDR, 1, PMBUS_READ_VOUT, &word));
	zassert_equal(word, 0x2222);
	zassert_ok(pmbus_read_word(pmbus, FAKE_ADDR, 0, PMBUS_READ_VOUT, &word));
	zassert_equal(word, 0x1111);

	/* No page is cached, every paged command selects its page */
	zassert_equal(fake.page_writes, 3);
}

ZTEST_USER(pmbus_controller, test_page_all)
{
	zassert_ok(pmbus_write_word(pmbus, FAKE_ADDR, PMBUS_PAGE_ALL, PMBUS_VOUT_COMMAND, 0x1234));
	zassert_equal(fake.regs[0][PMBUS_VOUT_COMMAND], 0x1234);
	zassert_equal(fake.regs[1][PMBUS_VOUT_COMMAND], 0x1234);

	zassert_ok(pmbus_send_byte(pmbus, FAKE_ADDR, PMBUS_PAGE_ALL, PMBUS_CLEAR_FAULTS));
	zassert_equal(fake.clear_faults_page, PMBUS_PAGE_ALL);
}

ZTEST_USER(pmbus_controller, test_page_invalid)
{
	uint16_t word;
	uint8_t byte;

	zassert_equal(pmbus_read_word(pmbus, FAKE_ADDR, PMBUS_PAGE_ALL, PMBUS_READ_VOUT, &word),
		      -EINVAL);
	zassert_equal(pmbus_read_byte(pmbus, FAKE_ADDR, PMBUS_PAGE_ALL, PMBUS_STATUS_BYTE, &byte),
		      -EINVAL);
	zassert_equal(pmbus_read_word(pmbus, FAKE_ADDR, PMBUS_PAGE_MAX + 1, PMBUS_READ_VOUT, &word),
		      -EINVAL);
	zassert_equal(pmbus_write_word(pmbus, FAKE_ADDR, PMBUS_PAGE_MAX + 1, PMBUS_VIN_ON, 0),
		      -EINVAL);
	zassert_equal(fake.page_writes, 0);
}

ZTEST_USER(pmbus_controller, test_byte_word)
{
	uint16_t word;
	uint8_t byte;

	zassert_ok(pmbus_write_byte(pmbus, FAKE_ADDR, 0, PMBUS_OPERATION, 0x80));
	zassert_equal(fake.regs[0][PMBUS_OPERATION], 0x80);
	zassert_ok(pmbus_read_byte(pmbus, FAKE_ADDR, 0, PMBUS_OPERATION, &byte));
	zassert_equal(byte, 0x80);

	zassert_ok(pmbus_write_word(pmbus, FAKE_ADDR, 1, PMBUS_VIN_ON, 0xCAFE));
	zassert_equal(fake.regs[1][PMBUS_VIN_ON], 0xCAFE);
	zassert_ok(pmbus_read_word(pmbus, FAKE_ADDR, 1, PMBUS_VIN_ON, &word));
	zassert_equal(word, 0xCAFE);

	zassert_ok(pmbus_send_byte(pmbus, FAKE_ADDR, PMBUS_PAGE_NONE, PMBUS_CLEAR_FAULTS));
	zassert_equal(fake.clear_faults, 1);
}

ZTEST_USER(pmbus_controller, test_page_nack)
{
	uint16_t word;

	atomic_set_bit(fake.nack, PMBUS_PAGE);
	zassert_equal(pmbus_read_word(pmbus, FAKE_ADDR, 1, PMBUS_READ_VOUT, &word), -EIO);
	zassert_equal(pmbus_write_word(pmbus, FAKE_ADDR, 1, PMBUS_VIN_ON, 0x1234), -EIO);
	zassert_equal(fake.regs[1][PMBUS_VIN_ON], 0);

	/* The lock is released after a failed PAGE */
	zassert_ok(pmbus_read_word(pmbus, FAKE_ADDR, PMBUS_PAGE_NONE, PMBUS_READ_VOUT, &word));
}

ZTEST_USER(pmbus_controller, test_nack)
{
	uint8_t byte;

	atomic_set_bit(fake.nack, PMBUS_READ_IIN);
	zassert_equal(pmbus_read_byte(pmbus, FAKE_ADDR, 0, PMBUS_READ_IIN, &byte), -EIO);

	fake.absent = true;
	zassert_equal(pmbus_send_byte(pmbus, FAKE_ADDR, PMBUS_PAGE_NONE, PMBUS_CLEAR_FAULTS), -EIO);
}

ZTEST_USER(pmbus_controller, test_pec)
{
	uint16_t word;

	zassert_ok(smbus_configure(smbus, SMBUS_MODE_CONTROLLER | SMBUS_MODE_PEC));
	fake.pec = true;

	fake.regs[1][PMBUS_READ_VIN] = 0xF0C8;
	zassert_ok(pmbus_read_word(pmbus, FAKE_ADDR, 1, PMBUS_READ_VIN, &word));
	zassert_equal(word, 0xF0C8);
	zassert_ok(pmbus_write_word(pmbus, FAKE_ADDR, 1, PMBUS_VIN_ON, 0x1234));
	zassert_equal(fake.regs[1][PMBUS_VIN_ON], 0x1234);
	zassert_equal(fake.cml, 0);

	fake.pec = false;
	zassert_equal(pmbus_read_word(pmbus, FAKE_ADDR, 1, PMBUS_READ_VIN, &word), -EIO);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	fake_pmbus_dev_reset(&fake);
	zassert_ok(smbus_configure(smbus, SMBUS_MODE_CONTROLLER));
}

static void *setup(void)
{
	zassert_true(device_is_ready(pmbus));
	zassert_ok(fake_pmbus_dev_register(&fake, DEVICE_DT_GET(DT_NODELABEL(i2c_fake)), FAKE_ADDR,
					   2, 0));
	k_object_access_all_grant(pmbus);
	k_object_access_all_grant(smbus);

	return NULL;
}

ZTEST_SUITE(pmbus_controller, NULL, setup, before, NULL, NULL);
