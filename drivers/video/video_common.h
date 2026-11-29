/*
 * SPDX-FileCopyrightText: Copyright tinyVision.ai Inc.
 * SPDX-FileCopyrightText: Copyright 2025 NXP
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_COMMON_H
#define ZEPHYR_DRIVERS_VIDEO_COMMON_H

#include <stddef.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/types.h>

/**
 * @brief Video control and devices initialization
 * @{
 */

/**
 * @brief Register a new @ref video_device globally
 *
 * @param name Arbitrary name given to the video device
 * @param device Pointer to the @ref device struct to initialize
 * @param source Pointer to the @ref device struct of the source device if any or @c NULL
 */
#define VIDEO_DEVICE_DEFINE(name, device, source)                                                  \
	static STRUCT_SECTION_ITERABLE(video_device, name) = {                                     \
		.dev = device,                                                                     \
		.src_dev = source,                                                                 \
		.ctrls = SYS_DLIST_STATIC_INIT(&name.ctrls),                                       \
	}

/**
 * @brief Register a video control with its device
 *
 * The driver fills the control fields before calling this function. @c id is mandatory, as well
 * as the value @c range of integer controls, whose @c step defaults to 1. The @c type and
 * @c flags of standard controls are derived from @c id. Private controls (from
 * @c VIDEO_CID_PRIVATE_BASE) keep the @c type set by the driver, @ref VIDEO_CTRL_TYPE_INTEGER by
 * default. The range of a boolean control is fixed to 0..1 and that of a menu control starts at
 * 0 with a step of 1. A standard menu control gets its standard @c menu unless the driver sets
 * one. A menu control whose @c max is left at 0 is sized from its NULL-terminated @c menu; one
 * sized by the driver may have no @c menu, but a menu it has must cover @c max. An integer menu
 * control requires @c int_menu and @c max.
 *
 * The control is linked in a list, so it must stay in memory for the lifetime of the device.
 *
 * @param ctrl Video control to register, with its fields set by the driver
 * @param dev Device to which this control is associated
 *
 * @retval 0 on success
 * @retval -EINVAL if a parameter or a mandatory field is invalid
 * @retval -ERANGE if the value range is inconsistent with the control type
 */
int video_register_ctrl(struct video_ctrl *ctrl, const struct device *dev);

/**
 * @brief Register an array of video controls with their device
 *
 * Calls video_register_ctrl() on each control of the array.
 *
 * @param ctrls Array of video controls
 * @param num Number of video controls to register
 * @param dev Device to which these controls are associated
 *
 * @retval 0 on success
 * @return Negative error code of the first failed registration
 */
int video_register_ctrls(struct video_ctrl *ctrls, size_t num, const struct device *dev);

/**
 * @brief Cluster related video controls together
 *
 * @param ctrls Pointer to the first video control
 * @param sz Number of video controls to cluster together
 *
 * @retval 0 on success
 * @return Negative error code on failure
 */
int video_cluster_ctrl(struct video_ctrl *ctrls, uint8_t sz);

/**
 * @brief Cluster related video controls together, first set as "auto" control
 *
 * @param ctrls Pointer to the first video control
 * @param sz Number of video controls to cluster together
 * @param manual_val Value of the first control that selects manual mode, for example 0 for
 *                   a boolean auto control or @ref VIDEO_EXPOSURE_MANUAL for
 *                   @ref VIDEO_CID_EXPOSURE_AUTO
 * @param set_volatile Mark this cluster as volatile controls
 *
 * @retval 0 on success
 * @return Negative error code on failure
 */
int video_auto_cluster_ctrl(struct video_ctrl *ctrls, uint8_t sz, int32_t manual_val,
			    bool set_volatile);

/**
 * @brief Link frequencies allowed by a devicetree endpoint, as an array initializer
 *
 * Expands to the @c link-frequencies property of the endpoint, in Hz, or to a single zero when
 * the endpoint does not have the property. @ref VIDEO_DT_LINK_FREQS_NUM gives the number of
 * valid entries.
 *
 * @param endpoint Node identifier of the endpoint
 */
#define VIDEO_DT_LINK_FREQS(endpoint) DT_PROP_OR(endpoint, link_frequencies, {0})

/**
 * @brief Number of link frequencies allowed by a devicetree endpoint
 *
 * @param endpoint Node identifier of the endpoint
 *
 * @return Length of the @c link-frequencies property, 0 when the endpoint does not have it
 */
#define VIDEO_DT_LINK_FREQS_NUM(endpoint) DT_PROP_LEN_OR(endpoint, link_frequencies, 0)

/**
 * @brief Find which link frequencies of a driver the devicetree allows
 *
 * A transmitter driver, such as an image sensor, calls this at initialization with the
 * @c link-frequencies of its endpoint and the link frequencies it can generate, usually the menu
 * of its @ref VIDEO_CID_LINK_FREQ control. It must then only use the frequencies whose bit is
 * set. A devicetree that does not list any frequency does not restrict the driver.
 *
 * @param dt_freqs Link frequencies of the endpoint in Hz, see @ref VIDEO_DT_LINK_FREQS
 * @param dt_num Number of entries in @p dt_freqs, 0 when the endpoint lists none
 * @param drv_freqs Link frequencies supported by the driver in Hz
 * @param drv_num Number of entries in @p drv_freqs, 32 at most
 * @param bitmap Set to one bit per entry of @p drv_freqs, bit 0 for the first one, set when the
 *               frequency is allowed
 *
 * @retval 0 At least one frequency of the driver is allowed
 * @retval -ENOENT The devicetree lists frequencies and the driver supports none of them
 * @retval -EINVAL Invalid argument
 */
int video_link_freq_to_bitmap(const uint32_t *dt_freqs, size_t dt_num, const int64_t *drv_freqs,
			      size_t drv_num, uint32_t *bitmap);

/**
 * @}
 */

/**
 * @defgroup video_cci Video Camera Control Interface (CCI) handling
 *
 * The Camera Control Interface (CCI) is an I2C communication scheme part of MIPI-CSI.
 * It defines how register addresses and register values are packed into I2C messages.
 *
 * After the I2C device address, I2C messages payload contain:
 *
 * 1. The 8-bit or 16-bit of the address in big-endian, written to the device.
 * 2. The 8-bit of the register data either read or written.
 *
 * To write to registers larger than 8-bit, multiple read/writes messages are issued.
 * Endianness and segmentation of larger registers are defined on a per-sensor basis.
 *
 * @{
 */

/**
 * @brief Register for building tables supporting 8/16 bit address and 8/16/24/32 bit value sizes.
 *
 * A flag in the address indicates the size of the register address, and the size and endianness of
 * the value.
 *
 * If willing to save space on large register tables, a more compact version @ref video_reg8 and
 * @ref video_reg16 can be used, however only supporting 8-bit values .
 *
 * The data field is in CPU-native endianness, and the library functions will perform the
 * endianness swap as needed while transmitting data.
 */
struct video_reg {
	/** Address of the register, and other flags if used with the @ref video_cci API. */
	uint32_t addr;
	/** Value to write to this address */
	uint32_t data;
};

/** Register for building tables supporting 8-bit addresses and 8-bit value sizes */
struct video_reg8 {
	/** Address of the register */
	uint8_t addr;
	/** Value to write to this address */
	uint8_t data;
};

/** Register for building tables supporting 16-bit addresses and 8-bit value sizes */
struct video_reg16 {
	/** Address of the register */
	uint16_t addr;
	/** Value to write to this address */
	uint8_t data;
};

/** @cond INTERNAL_HIDDEN */
#define VIDEO_REG_ENDIANNESS_MASK		(uint32_t)(GENMASK(24, 24))
#define VIDEO_REG_ADDR_SIZE_MASK		(uint32_t)(GENMASK(23, 20))
#define VIDEO_REG_DATA_SIZE_MASK		(uint32_t)(GENMASK(19, 16))
#define VIDEO_REG_ADDR_MASK			(uint32_t)(GENMASK(15, 0))

#define VIDEO_REG(addr_size, data_size, endianness)                                                \
	(FIELD_PREP(VIDEO_REG_ADDR_SIZE_MASK, (addr_size)) |                                       \
	 FIELD_PREP(VIDEO_REG_DATA_SIZE_MASK, (data_size)) |                                       \
	 FIELD_PREP(VIDEO_REG_ENDIANNESS_MASK, (endianness)))
/** @endcond */

/**
 * @defgroup video_cci_reg_flags Flags describing a Video CCI register
 *
 * For a given drivers, register sizes are not expected to change, so macros can be used when
 * defining registers:
 *
 * @code{.c}
 * #define SENSORNAME_REG8(addr)  ((uint32_t)(addr) | VIDEO_REG_ADDR16_DATA8)
 * #define SENSORNAME_REG16(addr) ((uint32_t)(addr) | VIDEO_REG_ADDR16_DATA16_LE)
 * #define SENSORNAME_REG24(addr) ((uint32_t)(addr) | VIDEO_REG_ADDR16_DATA24_LE)
 * @endcode
 *
 * Then the macros can be used directly in register definitions:
 *
 * @code{.c}
 * #define SENSORNAME_REG_EXPOSURE_LEVEL SENSORNAME_REG16(0x3060)
 * #define SENSORNAME_REG_AN_GAIN_LEVEL  SENSORNAME_REG8(0x3062)
 * ...
 * video_write_cci_reg(&cfg->i2c, SENSORNAME_REG_EXPOSURE_LEVEL, 3000);
 * video_write_cci_reg(&cfg->i2c, SENSORNAME_REG_AN_GAIN_LEVEL, 220);
 * @endcode
 *
 * Or used directly inline:
 * @code{.c}
 * video_write_cci_reg(&cfg->i2c, SENSORNAME_REG16(0x3060), 3000);
 * video_write_cci_reg(&cfg->i2c, SENSORNAME_REG8(0x3062), 220);
 * @endcode
 *
 * As well as in register tables:
 *
 * @code{.c}
 * struct video_reg init_regs[] = {
 *	{SENSORNAME_REG_EXPOSURE_LEVEL, 2000},
 *	{SENSORNAME_REG_AN_GAIN_LEVEL, 180},
 *	...
 *	{0},
 * };
 * @endcode
 *
 * @{
 */
/** Flag a register as 8-bit address size, 8-bit data size */
#define VIDEO_REG_ADDR8_DATA8		VIDEO_REG(1, 1, false)
/** Flag a register as 8-bit address size, 16-bit data size, little-endian */
#define VIDEO_REG_ADDR8_DATA16_LE	VIDEO_REG(1, 2, false)
/** Flag a register as 8-bit address size, 16-bit data size, big-endian */
#define VIDEO_REG_ADDR8_DATA16_BE	VIDEO_REG(1, 2, true)
/** Flag a register as 8-bit address size, 24-bit data size, little-endian */
#define VIDEO_REG_ADDR8_DATA24_LE	VIDEO_REG(1, 3, false)
/** Flag a register as 8-bit address size, 24-bit data size, big-endian */
#define VIDEO_REG_ADDR8_DATA24_BE	VIDEO_REG(1, 3, true)
/** Flag a register as 8-bit address size, 32-bit data size, little-endian */
#define VIDEO_REG_ADDR8_DATA32_LE	VIDEO_REG(1, 4, false)
/** Flag a register as 8-bit address size, 32-bit data size, big-endian */
#define VIDEO_REG_ADDR8_DATA32_BE	VIDEO_REG(1, 4, true)
/** Flag a register as 16-bit address size, 8-bit data size */
#define VIDEO_REG_ADDR16_DATA8		VIDEO_REG(2, 1, false)
/** Flag a register as 16-bit address size, 16-bit data size, little-endian */
#define VIDEO_REG_ADDR16_DATA16_LE	VIDEO_REG(2, 2, false)
/** Flag a register as 16-bit address size, 16-bit data size, big-endian */
#define VIDEO_REG_ADDR16_DATA16_BE	VIDEO_REG(2, 2, true)
/** Flag a register as 16-bit address size, 24-bit data size, little-endian */
#define VIDEO_REG_ADDR16_DATA24_LE	VIDEO_REG(2, 3, false)
/** Flag a register as 16-bit address size, 24-bit data size, big-endian */
#define VIDEO_REG_ADDR16_DATA24_BE	VIDEO_REG(2, 3, true)
/** Flag a register as 16-bit address size, 32-bit data size, little-endian */
#define VIDEO_REG_ADDR16_DATA32_LE	VIDEO_REG(2, 4, false)
/** Flag a register as 16-bit address size, 32-bit data size, big-endian */
#define VIDEO_REG_ADDR16_DATA32_BE	VIDEO_REG(2, 4, true)
/** @} */

/**
 * @brief Write a Camera Control Interface register value with the specified address and size.
 *
 * The size of the register address and register data passed as flags in the high bits of
 * @p reg_addr in the unused bits of the address.
 *
 * @brief i2c Reference to the video device on an I2C bus.
 * @brief reg_addr Address of the register to fill with @p reg_data along with size information.
 * @brief reg_data Value to write at this address, the size to write is encoded in the address.
 */
int video_write_cci_reg(const struct i2c_dt_spec *i2c, uint32_t reg_addr, uint32_t reg_data);


/**
 * @brief Perform a read-modify-write operation on a register given an address, mask and value.
 *
 * The size of the register address and register data passed as flags in the high bits of
 * @p reg_addr in the unused bits of the address.
 *
 * @brief i2c Reference to the video device on an I2C bus.
 * @brief reg_addr Address of the register to fill with @p reg_data along with size information.
 * @brief field_mask Mask of the field to insert into the existing value.
 * @brief field_value Value to write at this address, the size to write is encoded in the address.
 */
int video_modify_cci_reg(const struct i2c_dt_spec *i2c, uint32_t reg_addr, uint32_t field_mask,
			 uint32_t field_value);

/**
 * @brief Read a Camera Control Interface register value from the specified address and size.
 *
 * The size of the register address and register data passed as flags in the high bits of
 * @p reg_addr in the unused bits of the address.
 *
 * @brief i2c Reference to the video device on an I2C bus.
 * @brief reg_addr Address of the register to fill with @p reg_data along with size information.
 * @brief reg_data Value to write at this address, the size to write is encoded in the address.
 *                  This is a 32-bit integer pointer even when reading 8-bit or 16 bits value.
 */
int video_read_cci_reg(const struct i2c_dt_spec *i2c, uint32_t reg_addr, uint32_t *reg_data);

/**
 * @brief Write a complete table of registers to a device one by one.
 *
 * The address present in the registers need to be encoding the size information using the macros
 * such as @ref VIDEO_REG_ADDR16_DATA8. The last element must be empty (@c {0}) to mark the end of
 * the table.
 *
 * @brief i2c Reference to the video device on an I2C bus.
 * @brief regs Array of address/value pairs to write to the device sequentially.
 * @brief num_regs Number of registers entries in the table.
 */
int video_write_cci_multiregs(const struct i2c_dt_spec *i2c, const struct video_reg *regs,
			      size_t num_regs);

/**
 * @brief Write a complete table of registers to a device one by one.
 *
 * The registers address are 8-bit wide and values are 8-bit wide.
 *
 * @brief i2c Reference to the video device on an I2C bus.
 * @brief regs Array of address/value pairs to write to the device sequentially.
 * @brief num_regs Number of registers entries in the table.
 */
int video_write_cci_multiregs8(const struct i2c_dt_spec *i2c, const struct video_reg8 *regs,
			       size_t num_regs);

/**
 * @brief Write a complete table of registers to a device one by one.
 *
 * The registers address are 16-bit wide and values are 8-bit wide.
 *
 * @brief i2c Reference to the video device on an I2C bus.
 * @brief regs Array of address/value pairs to write to the device sequentially.
 * @brief num_regs Number of registers entries in the table.
 */
int video_write_cci_multiregs16(const struct i2c_dt_spec *i2c, const struct video_reg16 *regs,
				size_t num_regs);

/** Continuous block of register entries supporting 8-bit or 16-bit address encoded with
 *  CCI size flags and variable length data
 */
struct video_block_reg {
	/** Starting register address with CCI flags (e.g. VIDEO_REG_ADDR16_DATA8) */
	uint32_t addr;
	/** Number of contiguous registers / data bytes */
	uint16_t num_regs;
	/** Pointer to array of contiguous data bytes */
	const uint8_t *data;
};

/** Macro to initialize a struct video_block_reg element with generic address */
#define VIDEO_BLOCK_REG(start_addr, ...)                                                           \
	{                                                                                          \
		.addr = (start_addr), .num_regs = sizeof((const uint8_t[]){__VA_ARGS__}),          \
		.data = (const uint8_t[])                                                          \
		{                                                                                  \
			__VA_ARGS__                                                                \
		}                                                                                  \
	}

/** Macro to initialize a struct video_block_reg element with 8-bit address */
#define VIDEO_BLOCK_REG8(start_addr, ...)                                                          \
	{                                                                                          \
		.addr = (start_addr) | VIDEO_REG_ADDR8_DATA8,                                      \
		.num_regs = sizeof((const uint8_t[]){__VA_ARGS__}), .data = (const uint8_t[])      \
		{                                                                                  \
			__VA_ARGS__                                                                \
		}                                                                                  \
	}

/** Macro to initialize a struct video_block_reg element with 16-bit address */
#define VIDEO_BLOCK_REG16(start_addr, ...)                                                         \
	{                                                                                          \
		.addr = (start_addr) | VIDEO_REG_ADDR16_DATA8,                                     \
		.num_regs = sizeof((const uint8_t[]){__VA_ARGS__}), .data = (const uint8_t[])      \
		{                                                                                  \
			__VA_ARGS__                                                                \
		}                                                                                  \
	}

/**
 * @brief Write contiguous blocks starting at generic register addresses using zero-copy.
 *
 * The block addresses are the generic address encoding the address size information using the
 * @ref VIDEO_REG_ADDR16_DATA8 and @ref VIDEO_REG_ADDR8_DATA8.
 * The values in the block are 8-bit wide.
 *
 * @brief i2c Reference to the video device on an I2C bus.
 * @brief blocks Array of address/values blocks with size structures to write to the device
 * sequentially.
 * @brief num_blocks Number of block entries in the table.
 */
int video_write_cci_multiblocks_reg(const struct i2c_dt_spec *i2c,
				    const struct video_block_reg *blocks, size_t num_blocks);

/**
 * @}
 */

#endif /* ZEPHYR_DRIVERS_VIDEO_COMMON_H */
