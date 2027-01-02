/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/pmbus.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(pmbus, CONFIG_PMBUS_LOG_LEVEL);

int pmbus_probe(const struct pmbus_dt_spec *spec, uint8_t pages)
{
	uint8_t first = (pages == 1U) ? PMBUS_PAGE_NONE : 0U;
	bool probe_failed = false;
	uint16_t status;
	uint8_t capability;
	int ret;

	if (!device_is_ready(spec->bus)) {
		return -ENODEV;
	}

	if (pages == 0U || pages > PMBUS_PAGE_MAX + 1) {
		return -EINVAL;
	}

	/* Faults latched before are cleared below, so report them first */
	for (uint8_t page = 0U; page < pages; page++) {
		ret = pmbus_read_word(spec->bus, spec->addr, (pages == 1U) ? PMBUS_PAGE_NONE : page,
				      PMBUS_STATUS_WORD, &status);
		if (ret < 0) {
			LOG_DBG("0x%02x: no STATUS_WORD on page %u (%d)", spec->addr, page, ret);
			probe_failed = true;
		} else if (status != 0U) {
			LOG_WRN("0x%02x: STATUS_WORD 0x%04x on page %u", spec->addr, status, page);
		}
	}

	ret = pmbus_read_byte(spec->bus, spec->addr, first, PMBUS_CAPABILITY, &capability);
	if (ret < 0) {
		LOG_DBG("0x%02x: no CAPABILITY (%d)", spec->addr, ret);
		probe_failed = true;
	} else if ((capability & PMBUS_CAPABILITY_IEEE_HALF) != 0U) {
		LOG_ERR("0x%02x: IEEE half precision format not supported", spec->addr);
		return -ENOTSUP;
	}

	if (probe_failed) {
		ret = pmbus_send_byte(spec->bus, spec->addr,
				      (pages == 1U) ? PMBUS_PAGE_NONE : PMBUS_PAGE_ALL,
				      PMBUS_CLEAR_FAULTS);
		if (ret < 0) {
			LOG_ERR("0x%02x: no response (%d)", spec->addr, ret);
			return ret;
		}
	}

	return 0;
}

bool pmbus_cmd_supported(const struct pmbus_dt_spec *spec, uint8_t page, uint8_t cmd, size_t len)
{
	uint8_t clear_page = (page == PMBUS_PAGE_NONE) ? PMBUS_PAGE_NONE : PMBUS_PAGE_ALL;
	bool supported = false;
	uint8_t status;
	uint8_t cml;
	uint16_t word;
	int ret;

	if (len == 1U) {
		ret = pmbus_read_byte(spec->bus, spec->addr, page, cmd, &status);
	} else if (len == 2U) {
		ret = pmbus_read_word(spec->bus, spec->addr, page, cmd, &word);
	} else {
		return false;
	}

	if (ret == 0) {
		supported = true;

		ret = pmbus_read_byte(spec->bus, spec->addr, page, PMBUS_STATUS_BYTE, &status);
		if (ret < 0 || (status & PMBUS_STATUS_BYTE_CML) == 0U) {
			return true;
		}

		ret = pmbus_read_byte(spec->bus, spec->addr, page, PMBUS_STATUS_CML, &cml);
		if (ret == 0 && (cml & PMBUS_STATUS_CML_INVALID_CMD) != 0U) {
			supported = false;
		}
	}

	(void)pmbus_send_byte(spec->bus, spec->addr, clear_page, PMBUS_CLEAR_FAULTS);

	return supported;
}

int pmbus_read_value(const struct pmbus_dt_spec *spec, uint8_t page, uint8_t cmd, int32_t *val)
{
	uint8_t mode;
	uint16_t raw;
	int ret;

	switch (cmd) {
	case PMBUS_READ_VOUT:
		ret = pmbus_read_byte(spec->bus, spec->addr, page, PMBUS_VOUT_MODE, &mode);
		if (ret < 0) {
			return ret;
		}

		if (FIELD_GET(PMBUS_VOUT_MODE_MODE_MASK, mode) != PMBUS_VOUT_MODE_ULINEAR16) {
			return -ENOTSUP;
		}
		break;
	case PMBUS_READ_VIN:
	case PMBUS_READ_IIN:
	case PMBUS_READ_IOUT:
	case PMBUS_READ_TEMPERATURE_1:
	case PMBUS_READ_TEMPERATURE_2:
	case PMBUS_READ_TEMPERATURE_3:
	case PMBUS_READ_POUT:
	case PMBUS_READ_PIN:
		break;
	default:
		return -ENOTSUP;
	}

	ret = pmbus_read_word(spec->bus, spec->addr, page, cmd, &raw);
	if (ret < 0) {
		return ret;
	}

	if (cmd == PMBUS_READ_VOUT) {
		return pmbus_ulinear16_to_milli(
			raw, sign_extend(FIELD_GET(PMBUS_VOUT_MODE_PARAM_MASK, mode), 4), val);
	}

	return pmbus_linear11_to_milli(raw, val);
}
