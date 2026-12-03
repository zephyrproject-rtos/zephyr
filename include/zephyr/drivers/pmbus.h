/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup pmbus_interface
 * @brief PMBus (Power Management Bus) controller API.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_PMBUS_H_
#define ZEPHYR_INCLUDE_DRIVERS_PMBUS_H_

/**
 * @brief Interfaces for PMBus controllers.
 * @defgroup pmbus_interface PMBus
 * @since 4.6
 * @version 0.1.0
 * @ingroup io_interfaces
 * @{
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/pmbus/pmbus_cmd.h>
#include <zephyr/drivers/pmbus/pmbus_format.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Page argument for a device without the PAGE command, no PAGE is sent */
#define PMBUS_PAGE_NONE 0xFE

/** Highest page number defined by the specification */
#define PMBUS_PAGE_MAX 0x1F

/**
 * @brief Complete PMBus DT information
 */
struct pmbus_dt_spec {
	/** PMBus controller */
	const struct device *bus;
	/** Address of the PMBus device */
	uint16_t addr;
};

/**
 * @brief Structure initializer for pmbus_dt_spec from devicetree
 *
 * @param node_id Devicetree node identifier of a device on a PMBus controller.
 */
#define PMBUS_DT_SPEC_GET(node_id)                                                                 \
	{                                                                                          \
		.bus = DEVICE_DT_GET(DT_BUS(node_id)),                                             \
		.addr = DT_REG_ADDR(node_id),                                                      \
	}

/**
 * @brief Structure initializer for pmbus_dt_spec from devicetree instance
 *
 * @param inst Devicetree instance number.
 */
#define PMBUS_DT_SPEC_INST_GET(inst) PMBUS_DT_SPEC_GET(DT_DRV_INST(inst))

/**
 * @cond INTERNAL_HIDDEN
 *
 * These are for internal use only, so skip these in public documentation.
 */

/**
 * @brief Perform a Read Byte command on a page.
 * See pmbus_read_byte() for argument description.
 */
typedef int (*pmbus_api_read_byte_t)(const struct device *dev, uint16_t addr, uint8_t page,
				     uint8_t cmd, uint8_t *val);

/**
 * @brief Perform a Read Word command on a page.
 * See pmbus_read_word() for argument description.
 */
typedef int (*pmbus_api_read_word_t)(const struct device *dev, uint16_t addr, uint8_t page,
				     uint8_t cmd, uint16_t *val);

/**
 * @brief Perform a Send Byte command on a page.
 * See pmbus_send_byte() for argument description.
 */
typedef int (*pmbus_api_send_byte_t)(const struct device *dev, uint16_t addr, uint8_t page,
				     uint8_t cmd);

/**
 * @brief Perform a Write Byte command on a page.
 * See pmbus_write_byte() for argument description.
 */
typedef int (*pmbus_api_write_byte_t)(const struct device *dev, uint16_t addr, uint8_t page,
				      uint8_t cmd, uint8_t val);

/**
 * @brief Perform a Write Word command on a page.
 * See pmbus_write_word() for argument description.
 */
typedef int (*pmbus_api_write_word_t)(const struct device *dev, uint16_t addr, uint8_t page,
				      uint8_t cmd, uint16_t val);

/** @endcond */

/**
 * @driver_ops{PMBus}
 */
__subsystem struct pmbus_driver_api {
	/** @driver_ops_mandatory @copybrief pmbus_read_byte */
	pmbus_api_read_byte_t read_byte;
	/** @driver_ops_mandatory @copybrief pmbus_read_word */
	pmbus_api_read_word_t read_word;
	/** @driver_ops_mandatory @copybrief pmbus_send_byte */
	pmbus_api_send_byte_t send_byte;
	/** @driver_ops_mandatory @copybrief pmbus_write_byte */
	pmbus_api_write_byte_t write_byte;
	/** @driver_ops_mandatory @copybrief pmbus_write_word */
	pmbus_api_write_word_t write_word;
};

/** @cond INTERNAL_HIDDEN */
static inline bool z_pmbus_page_valid(uint8_t page, bool write)
{
	return page <= PMBUS_PAGE_MAX || page == PMBUS_PAGE_NONE ||
	       (write && page == PMBUS_PAGE_ALL);
}
/** @endcond */

/**
 * @name Commands
 *
 * Unless @p page is @ref PMBUS_PAGE_NONE, the controller sends the PAGE
 * command before the command, and no other command reaches the bus in
 * between. @ref PMBUS_PAGE_ALL is accepted only for writes.
 *
 * Packet Error Checking is a setting of the SMBus controller below the PMBus
 * controller, see smbus_configure().
 * @{
 */

/**
 * @brief Read Byte command.
 *
 * @param dev PMBus controller.
 * @param addr Address of the PMBus device.
 * @param page Page to select, or @ref PMBUS_PAGE_NONE.
 * @param cmd Command code.
 * @param val Byte read.
 *
 * @retval 0 on success.
 * @retval -EINVAL for an invalid page.
 * @retval <0 negative errno from the bus.
 */
__syscall int pmbus_read_byte(const struct device *dev, uint16_t addr, uint8_t page, uint8_t cmd,
			      uint8_t *val);

static inline int z_impl_pmbus_read_byte(const struct device *dev, uint16_t addr, uint8_t page,
					 uint8_t cmd, uint8_t *val)
{
	if (!z_pmbus_page_valid(page, false)) {
		return -EINVAL;
	}

	return DEVICE_API_GET(pmbus, dev)->read_byte(dev, addr, page, cmd, val);
}

/**
 * @brief Read Word command.
 *
 * @param dev PMBus controller.
 * @param addr Address of the PMBus device.
 * @param page Page to select, or @ref PMBUS_PAGE_NONE.
 * @param cmd Command code.
 * @param val Word read.
 *
 * @retval 0 on success.
 * @retval -EINVAL for an invalid page.
 * @retval <0 negative errno from the bus.
 */
__syscall int pmbus_read_word(const struct device *dev, uint16_t addr, uint8_t page, uint8_t cmd,
			      uint16_t *val);

static inline int z_impl_pmbus_read_word(const struct device *dev, uint16_t addr, uint8_t page,
					 uint8_t cmd, uint16_t *val)
{
	if (!z_pmbus_page_valid(page, false)) {
		return -EINVAL;
	}

	return DEVICE_API_GET(pmbus, dev)->read_word(dev, addr, page, cmd, val);
}

/**
 * @brief Send Byte command.
 *
 * @param dev PMBus controller.
 * @param addr Address of the PMBus device.
 * @param page Page to select, @ref PMBUS_PAGE_ALL or @ref PMBUS_PAGE_NONE.
 * @param cmd Command code.
 *
 * @retval 0 on success.
 * @retval -EINVAL for an invalid page.
 * @retval <0 negative errno from the bus.
 */
__syscall int pmbus_send_byte(const struct device *dev, uint16_t addr, uint8_t page, uint8_t cmd);

static inline int z_impl_pmbus_send_byte(const struct device *dev, uint16_t addr, uint8_t page,
					 uint8_t cmd)
{
	if (!z_pmbus_page_valid(page, true)) {
		return -EINVAL;
	}

	return DEVICE_API_GET(pmbus, dev)->send_byte(dev, addr, page, cmd);
}

/**
 * @brief Write Byte command.
 *
 * @param dev PMBus controller.
 * @param addr Address of the PMBus device.
 * @param page Page to select, @ref PMBUS_PAGE_ALL or @ref PMBUS_PAGE_NONE.
 * @param cmd Command code.
 * @param val Byte to write.
 *
 * @retval 0 on success.
 * @retval -EINVAL for an invalid page.
 * @retval <0 negative errno from the bus.
 */
__syscall int pmbus_write_byte(const struct device *dev, uint16_t addr, uint8_t page, uint8_t cmd,
			       uint8_t val);

static inline int z_impl_pmbus_write_byte(const struct device *dev, uint16_t addr, uint8_t page,
					  uint8_t cmd, uint8_t val)
{
	if (!z_pmbus_page_valid(page, true)) {
		return -EINVAL;
	}

	return DEVICE_API_GET(pmbus, dev)->write_byte(dev, addr, page, cmd, val);
}

/**
 * @brief Write Word command.
 *
 * @param dev PMBus controller.
 * @param addr Address of the PMBus device.
 * @param page Page to select, @ref PMBUS_PAGE_ALL or @ref PMBUS_PAGE_NONE.
 * @param cmd Command code.
 * @param val Word to write.
 *
 * @retval 0 on success.
 * @retval -EINVAL for an invalid page.
 * @retval <0 negative errno from the bus.
 */
__syscall int pmbus_write_word(const struct device *dev, uint16_t addr, uint8_t page, uint8_t cmd,
			       uint16_t val);

static inline int z_impl_pmbus_write_word(const struct device *dev, uint16_t addr, uint8_t page,
					  uint8_t cmd, uint16_t val)
{
	if (!z_pmbus_page_valid(page, true)) {
		return -EINVAL;
	}

	return DEVICE_API_GET(pmbus, dev)->write_word(dev, addr, page, cmd, val);
}

/** @} */

/**
 * @name Helpers for drivers of PMBus device functions
 *
 * A zephyr,pmbus-device node describes what the device provides, such as a
 * sensor, with child nodes whose reg is the page they belong to.
 * @{
 */

/**
 * @brief Page argument for a child node of a zephyr,pmbus-device node.
 *
 * @param node_id Devicetree node identifier of the child node.
 *
 * @return The reg of the child, or @ref PMBUS_PAGE_NONE when the device has
 *         a single page.
 */
#define PMBUS_DT_PAGE(node_id)                                                                     \
	((DT_PROP(DT_PARENT(node_id), pages) > 1) ? DT_REG_ADDR(node_id) : PMBUS_PAGE_NONE)

/**
 * @brief Probe a PMBus device.
 *
 * Logs a warning with the STATUS_WORD of each page that reports a fault,
 * before any CLEAR_FAULTS drops the faults latched before, then checks
 * CAPABILITY. A device that does not answer these commands is accepted;
 * CLEAR_FAULTS is then sent to drop the communication fault this raised in
 * the device. Meant for the init of the drivers of the child nodes.
 *
 * @param spec PMBus controller and device address.
 * @param pages Number of pages of the device, 1 if it has no PAGE command.
 *
 * @retval 0 on success.
 * @retval -ENODEV if the PMBus controller is not ready.
 * @retval -EINVAL if @p pages is 0 or above the pages the specification
 *         defines.
 * @retval -ENOTSUP if the device uses the IEEE half precision format.
 * @retval <0 negative errno from the bus.
 */
int pmbus_probe(const struct pmbus_dt_spec *spec, uint8_t pages);

/**
 * @brief Check if the device supports a read command.
 *
 * Reads the command and checks STATUS_CML for an invalid command, as a
 * device reports an unsupported command there when it cannot NACK it. The
 * fault is then cleared with CLEAR_FAULTS, which also clears any other
 * latched fault of the device, so it is meant to be used at initialization.
 *
 * @param spec PMBus controller and device address.
 * @param page Page to select, or @ref PMBUS_PAGE_NONE.
 * @param cmd Command code.
 * @param len Data length of the command, 1 or 2 bytes.
 *
 * @retval true if the command is supported.
 * @retval false otherwise.
 */
bool pmbus_cmd_supported(const struct pmbus_dt_spec *spec, uint8_t page, uint8_t cmd, size_t len);

/**
 * @brief Read a telemetry value.
 *
 * READ_VOUT is decoded with the VOUT_MODE of the page, read before it,
 * which must be the ULINEAR16 mode. The other commands are decoded as
 * LINEAR11.
 *
 * Supported commands: READ_VIN, READ_IIN, READ_VOUT, READ_IOUT,
 * READ_TEMPERATURE_1, READ_TEMPERATURE_2, READ_TEMPERATURE_3, READ_POUT and
 * READ_PIN.
 *
 * @param spec PMBus controller and device address.
 * @param page Page to select, or @ref PMBUS_PAGE_NONE.
 * @param cmd READ command code.
 * @param val Value in milli units: mV, mA, mW or milli degree Celsius.
 *
 * @retval 0 on success.
 * @retval -EINVAL for an invalid page.
 * @retval -ENOTSUP for another command, or for READ_VOUT when the device
 *         uses a mode other than ULINEAR16.
 * @retval -ERANGE if the value does not fit in 32 bits.
 * @retval <0 negative errno from the bus.
 */
int pmbus_read_value(const struct pmbus_dt_spec *spec, uint8_t page, uint8_t cmd, int32_t *val);

/** @} */

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#include <zephyr/syscalls/pmbus.h>

#endif /* ZEPHYR_INCLUDE_DRIVERS_PMBUS_H_ */
