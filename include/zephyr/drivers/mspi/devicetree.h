/*
 * Copyright (c) 2024, Ambiq Micro Inc. <www.ambiq.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief MSPI devicetree helper macros.
 * @ingroup mspi_devicetree
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MSPI_DEVICETREE_H_
#define ZEPHYR_INCLUDE_DRIVERS_MSPI_DEVICETREE_H_

/**
 * @brief MSPI Devicetree related macros
 * @defgroup mspi_devicetree MSPI Devicetree related macros
 * @ingroup mspi_interface
 * @{
 */

#include <zephyr/drivers/gpio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */
/* DesignWare selects hardware outputs by device index. */
#define MSPI_HW_CE_NUM(node_id)                                                                   \
	COND_CODE_1(DT_NODE_HAS_COMPAT(DT_BUS(node_id), snps_designware_ssi),                     \
		    (DT_REG_ADDR(node_id)),                                                       \
		    (COND_CODE_1(DT_NODE_HAS_PROP(node_id, mspi_ce),                              \
				 (DT_PROP_BY_IDX(node_id, mspi_ce, 0)), (0))))

#define MSPI_HW_CE_POLARITY(node_id)                                                              \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, mspi_ce),                                           \
		    ((enum mspi_ce_polarity)DT_PROP_BY_IDX(node_id, mspi_ce, 1)),                 \
		    (MSPI_CE_ACTIVE_LOW))

#define MSPI_CE_PREFERS_HW(node_id) DT_NODE_HAS_PROP(node_id, mspi_ce)

#define MSPI_HAS_CE_GPIO(node_id)                                                                 \
	UTIL_OR(DT_NODE_HAS_PROP(node_id, ce_gpio),                                               \
		DT_PROP_HAS_IDX(DT_BUS(node_id), ce_gpios, DT_REG_ADDR_RAW(node_id)))

/* Bitbang requires a GPIO CE for every peripheral. */
#define MSPI_USE_CE_GPIO(node_id)                                                                 \
	COND_CODE_1(MSPI_CE_PREFERS_HW(node_id), (0), (MSPI_HAS_CE_GPIO(node_id)))
/** @endcond */

/**
 * @brief Initialize a @ref mspi_ce from an MSPI child node.
 *
 * An explicit mspi-ce selects hardware CE.
 * Otherwise, use the device GPIO or its indexed controller GPIO if present.
 * With neither, default to hardware CE0, or the device index on DesignWare.
 * Bitbang requires a CE GPIO, enforced by a build assertion in the driver.
 * Keep the GPIO for identity checks even when hardware drives CE.
 *
 * @param node_id Devicetree node identifier for the MSPI device.
 */
#define MSPI_DEVICE_CE_DT(node_id)                                                                \
	{                                                                                         \
		.ce_mode = MSPI_USE_CE_GPIO(node_id) ? MSPI_CE_MODE_GPIO : MSPI_CE_MODE_HARDWARE, \
		.ce_num = MSPI_HW_CE_NUM(node_id),                                                \
		.ce_polarity = MSPI_HW_CE_POLARITY(node_id),                                      \
		.ce_gpio = MSPI_DEV_CE_GPIOS_DT_SPEC_GET(node_id),                                \
	}

/**
 * @brief Initialize a @ref mspi_ce from a devicetree instance.
 *
 * @param inst Devicetree instance number.
 */
#define MSPI_DEVICE_CE_DT_INST(inst) MSPI_DEVICE_CE_DT(DT_DRV_INST(inst))

/** @cond INTERNAL_HIDDEN */
#define Z_MSPI_CE_TIMING_CELL(node_id, idx)                                                       \
	COND_CODE_1(DT_PROP_HAS_IDX(node_id, mspi_ce_timing, idx),                                \
		    (DT_U64_C(DT_PROP_BY_IDX(node_id, mspi_ce_timing, idx))), (0ULL))

/* Optional high words follow the four standard timing cells. */
#define Z_MSPI_CE_MIN_DT(node_id, low, high)                                                      \
	(Z_MSPI_CE_TIMING_CELL(node_id, low) | (Z_MSPI_CE_TIMING_CELL(node_id, high) << 32))
/** @endcond */

/** @brief Get the minimum CE setup time in picoseconds for an MSPI device node. */
#define MSPI_CE_SETUP_DT(node_id) Z_MSPI_CE_MIN_DT(node_id, 0, 4)

/** @brief Get the minimum CE hold time in picoseconds for an MSPI device node. */
#define MSPI_CE_HOLD_DT(node_id) Z_MSPI_CE_MIN_DT(node_id, 1, 5)

/** @brief Get the minimum CE inactive time in picoseconds for an MSPI device node. */
#define MSPI_CE_MIN_INACTIVE_DT(node_id) Z_MSPI_CE_MIN_DT(node_id, 2, 6)

/** @brief Get the maximum CE active time in microseconds for an MSPI device node. */
#define MSPI_CE_MAX_ACTIVE_DT(node_id) Z_MSPI_CE_TIMING_CELL(node_id, 3)

/**
 * @brief Initialize a @ref mspi_ce_timing from devicetree.
 *
 * Minimum delays use picoseconds and maximum active time uses microseconds
 * for both hardware and GPIO CE. Use the resolved property value, including
 * any device binding default. A missing value falls back to zero.
 *
 * @param node_id Devicetree node identifier for an MSPI device.
 */
#define MSPI_DEVICE_CE_TIMING_DT(node_id)                                                         \
	{                                                                                         \
		.t_ce_setup     = MSPI_CE_SETUP_DT(node_id),                                      \
		.t_ce_hold      = MSPI_CE_HOLD_DT(node_id),                                       \
		.t_ce_min_inact = MSPI_CE_MIN_INACTIVE_DT(node_id),                               \
		.t_ce_max_act   = MSPI_CE_MAX_ACTIVE_DT(node_id),                                 \
	}

/**
 * @brief Initialize a @ref mspi_ce_timing from a devicetree instance.
 *
 * @param inst Devicetree instance number.
 */
#define MSPI_DEVICE_CE_TIMING_DT_INST(inst) MSPI_DEVICE_CE_TIMING_DT(DT_DRV_INST(inst))

/**
 * @brief Initialize only the minimum delays of a @ref mspi_ce_timing from devicetree.
 *
 * Reads the minimum setup, hold and inactive times from devicetree but leaves
 * @c t_ce_max_act zero. Use this for configuration states where the active
 * time must not be bounded, such as a device's initialization or command mode,
 * and for devices whose datasheet sets no maximum CE assertion time.
 *
 * A device that does bound the active time in its operating mode should use
 * MSPI_DEVICE_CE_TIMING_DT() for that configuration instead.
 *
 * @param node_id Devicetree node identifier for an MSPI device.
 */
#define MSPI_DEVICE_CE_MINIMA_DT(node_id)                                                         \
	{                                                                                         \
		.t_ce_setup     = MSPI_CE_SETUP_DT(node_id),                                      \
		.t_ce_hold      = MSPI_CE_HOLD_DT(node_id),                                       \
		.t_ce_min_inact = MSPI_CE_MIN_INACTIVE_DT(node_id),                               \
		.t_ce_max_act   = 0U,                                                             \
	}

/**
 * @brief Initialize only the minimum delays of a @ref mspi_ce_timing from a
 *        devicetree instance.
 *
 * This is equivalent to
 * <tt>MSPI_DEVICE_CE_MINIMA_DT(DT_DRV_INST(inst))</tt>.
 *
 * Therefore, @c DT_DRV_COMPAT must already be defined before using this macro.
 *
 * @param inst Devicetree instance number.
 */
#define MSPI_DEVICE_CE_MINIMA_DT_INST(inst) MSPI_DEVICE_CE_MINIMA_DT(DT_DRV_INST(inst))

/**
 * @brief Structure initializer for <tt>struct mspi_dev_cfg</tt> from devicetree
 *
 * This helper macro expands to a static initializer for a <tt>struct
 * mspi_dev_cfg</tt> by reading the relevant data from the devicetree.
 *
 * @param mspi_dev Devicetree node identifier for the MSPI device whose
 *                 struct mspi_dev_cfg to create an initializer for
 */
#define MSPI_DEVICE_CONFIG_DT(mspi_dev)                                                           \
	{                                                                                         \
		.freq                 = DT_PROP(mspi_dev, mspi_max_frequency),                    \
		.io_mode              = DT_ENUM_IDX_OR(mspi_dev, mspi_io_mode,                    \
						MSPI_IO_MODE_SINGLE),                             \
		.data_rate            = DT_ENUM_IDX_OR(mspi_dev, mspi_data_rate,                  \
						MSPI_DATA_RATE_SINGLE),                           \
		.cpp                  = DT_ENUM_IDX_OR(mspi_dev, mspi_cpp_mode, MSPI_CPP_MODE_0), \
		.endian               = DT_ENUM_IDX_OR(mspi_dev, mspi_endian,                     \
						MSPI_XFER_LITTLE_ENDIAN),                         \
		.dqs_enable           = DT_PROP(mspi_dev, mspi_dqs_enable),                       \
		.rx_dummy             = DT_PROP_OR(mspi_dev, rx_dummy, 0),                        \
		.tx_dummy             = DT_PROP_OR(mspi_dev, tx_dummy, 0),                        \
		.read_cmd             = DT_PROP_OR(mspi_dev, read_command, 0),                    \
		.write_cmd            = DT_PROP_OR(mspi_dev, write_command, 0),                   \
		.cmd_length           = DT_ENUM_IDX_OR(mspi_dev, command_length, 0),              \
		.addr_length          = DT_ENUM_IDX_OR(mspi_dev, address_length, 0),              \
		.mem_boundary         = DT_PROP_OR(mspi_dev, memory_boundary, 0),                 \
		.ce_timing            = MSPI_DEVICE_CE_TIMING_DT(mspi_dev),                       \
	}

/**
 * @brief Structure initializer for <tt>struct mspi_dev_cfg</tt> from devicetree instance
 *
 * This is equivalent to
 * <tt>MSPI_DEVICE_CONFIG_DT(DT_DRV_INST(inst))</tt>.
 *
 * @param inst Devicetree instance number
 */
#define MSPI_DEVICE_CONFIG_DT_INST(inst) MSPI_DEVICE_CONFIG_DT(DT_DRV_INST(inst))

/**
 * @brief Structure initializer for <tt>struct mspi_memmap_cfg</tt> from devicetree
 *
 * This helper macro expands to a static initializer for a <tt>struct
 * mspi_memmap_cfg</tt> by reading the relevant data from the devicetree.
 *
 * @param mspi_dev Devicetree node identifier for the MSPI device whose
 *                 struct mspi_memmap_cfg to create an initializer for
 */
#define MSPI_MEMMAP_CONFIG_DT_NO_CHECK(mspi_dev)                                                  \
	{                                                                                         \
		.enable               = DT_PROP_BY_IDX(mspi_dev, memmap_config, 0),               \
		.address_offset       = DT_PROP_BY_IDX(mspi_dev, memmap_config, 1),               \
		.size                 = DT_PROP_BY_IDX(mspi_dev, memmap_config, 2),               \
		.permission           = DT_PROP_BY_IDX(mspi_dev, memmap_config, 3),               \
	}

/**
 * @brief Structure initializer for <tt>struct mspi_memmap_cfg</tt> from devicetree
 *
 * This helper macro check whether <tt>memmap_config</tt> binding exist first
 * before calling <tt>MSPI_MEMMAP_CONFIG_DT_NO_CHECK</tt>.
 *
 * @param mspi_dev Devicetree node identifier for the MSPI device whose
 *                 struct mspi_memmap_cfg to create an initializer for
 */
#define MSPI_MEMMAP_CONFIG_DT(mspi_dev)                                                           \
		COND_CODE_1(DT_NODE_HAS_PROP(mspi_dev, memmap_config),                            \
			(MSPI_MEMMAP_CONFIG_DT_NO_CHECK(mspi_dev)),                               \
			({}))

/**
 * @brief Structure initializer for <tt>struct mspi_memmap_cfg</tt> from devicetree instance
 *
 * This is equivalent to
 * <tt>MSPI_MEMMAP_CONFIG_DT(DT_DRV_INST(inst))</tt>.
 *
 * @param inst Devicetree instance number
 */
#define MSPI_MEMMAP_CONFIG_DT_INST(inst) MSPI_MEMMAP_CONFIG_DT(DT_DRV_INST(inst))

/**
 * @brief Structure initializer for <tt>struct mspi_scramble_cfg</tt> from devicetree
 *
 * This helper macro expands to a static initializer for a <tt>struct
 * mspi_scramble_cfg</tt> by reading the relevant data from the devicetree.
 *
 * @param mspi_dev Devicetree node identifier for the MSPI device whose
 *                 struct mspi_scramble_cfg to create an initializer for
 */
#define MSPI_SCRAMBLE_CONFIG_DT_NO_CHECK(mspi_dev)                                                \
	{                                                                                         \
		.enable               = DT_PROP_BY_IDX(mspi_dev, scramble_config, 0),             \
		.address_offset       = DT_PROP_BY_IDX(mspi_dev, scramble_config, 1),             \
		.size                 = DT_PROP_BY_IDX(mspi_dev, scramble_config, 2),             \
	}

/**
 * @brief Structure initializer for <tt>struct mspi_scramble_cfg</tt> from devicetree
 *
 * This helper macro check whether <tt>scramble_config</tt> binding exist first
 * before calling <tt>MSPI_SCRAMBLE_CONFIG_DT_NO_CHECK</tt>.
 *
 * @param mspi_dev Devicetree node identifier for the MSPI device whose
 *                 struct mspi_scramble_cfg to create an initializer for
 */
#define MSPI_SCRAMBLE_CONFIG_DT(mspi_dev)                                                         \
		COND_CODE_1(DT_NODE_HAS_PROP(mspi_dev, scramble_config),                          \
			(MSPI_SCRAMBLE_CONFIG_DT_NO_CHECK(mspi_dev)),                             \
			({}))

/**
 * @brief Structure initializer for <tt>struct mspi_scramble_cfg</tt> from devicetree instance
 *
 * This is equivalent to
 * <tt>MSPI_SCRAMBLE_CONFIG_DT(DT_DRV_INST(inst))</tt>.
 *
 * @param inst Devicetree instance number
 */
#define MSPI_SCRAMBLE_CONFIG_DT_INST(inst) MSPI_SCRAMBLE_CONFIG_DT(DT_DRV_INST(inst))

/**
 * @brief Structure initializer for <tt>struct mspi_dev_id</tt> from devicetree
 *
 * This helper macro expands to a static initializer for a <tt>struct
 * mspi_dev_id</tt> by reading the relevant data from the devicetree.
 *
 * @param mspi_dev Devicetree node identifier for the MSPI device whose
 *                 struct mspi_dev_id to create an initializer for
 */
#define MSPI_DEVICE_ID_DT(mspi_dev)                                                               \
	{                                                                                         \
		.ce                   = MSPI_DEVICE_CE_DT(mspi_dev),                              \
		.dev_idx              = DT_REG_ADDR(mspi_dev),                                    \
	}

/**
 * @brief Structure initializer for <tt>struct mspi_dev_id</tt> from devicetree instance
 *
 * This is equivalent to
 * <tt>MSPI_DEVICE_ID_DT(DT_DRV_INST(inst))</tt>.
 *
 * @param inst Devicetree instance number
 */
#define MSPI_DEVICE_ID_DT_INST(inst) MSPI_DEVICE_ID_DT(DT_DRV_INST(inst))


/**
 * @brief Get a <tt>struct gpio_dt_spec</tt> for an MSPI device's chip enable pin
 *
 * Use ce-gpio on the device if present, otherwise use the controller's
 * ce-gpios entry indexed by reg. The pin may identify a hardware CE.
 *
 * Example devicetree fragment:
 *
 * @code{.devicetree}
 *     gpio1: gpio@abcd0001 { ... };
 *
 *     gpio2: gpio@abcd0002 { ... };
 *
 *     mspi@abcd0003 {
 *             compatible = "ambiq,mspi";
 *             ce-gpios = <&gpio1 10 GPIO_ACTIVE_LOW>,
 *                        <&gpio2 20 GPIO_ACTIVE_LOW>;
 *
 *             a: mspi-dev-a@0 {
 *                     reg = <0>;
 *             };
 *
 *             b: mspi-dev-b@1 {
 *                     reg = <1>;
 *             };
 *     };
 * @endcode
 *
 * Example usage:
 *
 * @code{.c}
 *     MSPI_DEV_CE_GPIOS_DT_SPEC_GET(DT_NODELABEL(a)) \
 *           // { DEVICE_DT_GET(DT_NODELABEL(gpio1)), 10, GPIO_ACTIVE_LOW }
 *     MSPI_DEV_CE_GPIOS_DT_SPEC_GET(DT_NODELABEL(b)) \
 *           // { DEVICE_DT_GET(DT_NODELABEL(gpio2)), 20, GPIO_ACTIVE_LOW }
 * @endcode
 *
 * @param mspi_dev an MSPI device node identifier
 * @return #gpio_dt_spec struct corresponding with mspi_dev's chip enable
 */
#define MSPI_DEV_CE_GPIOS_DT_SPEC_GET(mspi_dev)                                                   \
	COND_CODE_1(DT_NODE_HAS_PROP(mspi_dev, ce_gpio),                                          \
		    (GPIO_DT_SPEC_GET(mspi_dev, ce_gpio)),                                        \
		    (GPIO_DT_SPEC_GET_BY_IDX_OR(DT_BUS(mspi_dev), ce_gpios,                       \
					       DT_REG_ADDR_RAW(mspi_dev), {})))

/**
 * @brief Get a <tt>struct gpio_dt_spec</tt> for an MSPI device's chip enable pin
 *
 * This is equivalent to
 * <tt>MSPI_DEV_CE_GPIOS_DT_SPEC_GET(DT_DRV_INST(inst))</tt>.
 *
 * @param inst Devicetree instance number
 * @return #gpio_dt_spec struct corresponding with mspi_dev's chip enable
 */
#define MSPI_DEV_CE_GPIOS_DT_SPEC_INST_GET(inst)                                                  \
		MSPI_DEV_CE_GPIOS_DT_SPEC_GET(DT_DRV_INST(inst))


/** @cond INTERNAL_HIDDEN */
#define Z_MSPI_CHILD_CE_GPIO(node_id) IF_ENABLED(DT_NODE_HAS_PROP(node_id, ce_gpio), (1,))

/* Ambiq verifies each device against the controller's required pin list. */
#define Z_MSPI_USE_CONTROLLER_GPIOS(node_id)                                                      \
	UTIL_OR(DT_NODE_HAS_COMPAT(node_id, ambiq_mspi_controller),                               \
		IS_EMPTY(DT_FOREACH_CHILD_STATUS_OKAY(node_id, Z_MSPI_CHILD_CE_GPIO)))

#define Z_MSPI_CE_GPIO_ENTRY(node_id)                                                             \
	[DT_REG_ADDR(node_id)] = MSPI_DEV_CE_GPIOS_DT_SPEC_GET(node_id),

#define Z_MSPI_CE_GPIO_BY_IDX(node_id, prop, idx)                                                 \
	GPIO_DT_SPEC_GET_BY_IDX_OR(node_id, prop, idx, {})
/** @endcond */

/**
 * @brief Get the GPIO identities of the devices on an MSPI controller.
 *
 * If any enabled device specifies ce-gpio, resolve each enabled device's
 * GPIO by reg. Keep the original controller array for Ambiq identity
 * checks and when no device specifies its own GPIO.
 *
 * @param node_id Devicetree node identifier for the MSPI controller
 * @return Array initializer of gpio_dt_spec indexed by device reg.
 */
#define MSPI_CE_GPIOS_DT_SPEC_GET(node_id)                                                        \
	{                                                                                         \
		COND_CODE_1(Z_MSPI_USE_CONTROLLER_GPIOS(node_id),                                 \
			    (IF_ENABLED(DT_NODE_HAS_PROP(node_id, ce_gpios),                      \
					(DT_FOREACH_PROP_ELEM_SEP(                                \
						node_id, ce_gpios, Z_MSPI_CE_GPIO_BY_IDX, (,))))), \
			    (DT_FOREACH_CHILD_STATUS_OKAY(node_id, Z_MSPI_CE_GPIO_ENTRY)))        \
	}

/**
 * @brief Get an array of <tt>struct gpio_dt_spec</tt> for an MSPI controller
 *
 * This is equivalent to
 * <tt>MSPI_CE_GPIOS_DT_SPEC_GET(DT_DRV_INST(inst))</tt>.
 *
 * @param inst Devicetree instance number
 * @return an array of gpio_dt_spec struct corresponding with mspi_dev's chip enables
 */
#define MSPI_CE_GPIOS_DT_SPEC_INST_GET(inst)                                                      \
		MSPI_CE_GPIOS_DT_SPEC_GET(DT_DRV_INST(inst))

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_DRIVERS_MSPI_DEVICETREE_H_ */
