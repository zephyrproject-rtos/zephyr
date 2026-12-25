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
/* Preserve the CE routing of existing controller bindings. */
#define MSPI_CE_BY_REG(node_id)                                                                   \
	DT_NODE_HAS_COMPAT(DT_BUS(node_id), snps_designware_ssi)

#define MSPI_HW_CE_NUM(node_id)                                                                   \
	COND_CODE_1(MSPI_CE_BY_REG(node_id), (DT_REG_ADDR(node_id)),                              \
		    (DT_PROP_OR(node_id, mspi_hardware_ce_num, 0)))

/* Ambiq requires the GPIO array for device identification even with hardware CE.
 * DesignWare uses an indexed GPIO even if the child inherits a CE number.
 */
#define MSPI_HAS_CE_GPIO(node_id)                                                                 \
	DT_PROP_HAS_IDX(DT_BUS(node_id), ce_gpios, DT_REG_ADDR_RAW(node_id))

#define MSPI_CE_PREFERS_HW(node_id)                                                               \
	COND_CODE_1(MSPI_CE_BY_REG(node_id), (0),                                                 \
		    (UTIL_OR(DT_NODE_HAS_COMPAT(DT_BUS(node_id), ambiq_mspi_controller),          \
			     DT_NODE_HAS_PROP(node_id, mspi_hardware_ce_num))))

#define MSPI_USE_CE_GPIO(node_id)                                                                 \
	COND_CODE_1(DT_NODE_HAS_COMPAT(DT_BUS(node_id), zephyr_mspi_bitbang_controller),          \
		    (1),                                                                          \
		    (COND_CODE_1(MSPI_CE_PREFERS_HW(node_id), (0), (MSPI_HAS_CE_GPIO(node_id)))))
/** @endcond */

/**
 * @brief Initialize a @ref mspi_ce from an MSPI child node.
 *
 * By default an explicit hardware CE number takes precedence over an indexed
 * GPIO. With neither, the default is hardware CE0. DesignWare uses the GPIO
 * or the device index. Ambiq uses hardware CE and bitbang uses GPIO.
 *
 * @param node_id Devicetree node identifier for the MSPI device.
 */
#define MSPI_DEVICE_CE_DT(node_id)                                                                \
	COND_CODE_1(MSPI_USE_CE_GPIO(node_id),                                                    \
		    ({                                                                            \
			.ce_mode = MSPI_CE_MODE_GPIO,                                             \
			.gpio = MSPI_DEV_CE_GPIOS_DT_SPEC_GET(node_id),                           \
		    }),                                                                           \
		    ({                                                                            \
			.ce_mode = MSPI_CE_MODE_HARDWARE,                                         \
			.ce_num = MSPI_HW_CE_NUM(node_id),                                        \
			.ce_polarity = DT_ENUM_IDX_OR(node_id, mspi_ce_polarity,                  \
						      MSPI_CE_ACTIVE_LOW),                        \
		    }))

/**
 * @brief Initialize a @ref mspi_ce from a devicetree instance.
 *
 * @param inst Devicetree instance number.
 */
#define MSPI_DEVICE_CE_DT_INST(inst) MSPI_DEVICE_CE_DT(DT_DRV_INST(inst))

/** @cond INTERNAL_HIDDEN */
#define Z_MSPI_CE_MIN_DT(node_id, prop) DT_U64_C(DT_PROP_OR(node_id, prop, 0))
/** @endcond */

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
		.t_ce_max_act   = DT_PROP_OR(node_id, mspi_ce_max_active_us, 0),                  \
		.t_ce_setup     = Z_MSPI_CE_MIN_DT(node_id, mspi_ce_setup),                       \
		.t_ce_hold      = Z_MSPI_CE_MIN_DT(node_id, mspi_ce_hold),                        \
		.t_ce_min_inact = Z_MSPI_CE_MIN_DT(node_id, mspi_ce_min_inactive),                \
	}

/**
 * @brief Initialize a @ref mspi_ce_timing from a devicetree instance.
 *
 * @param inst Devicetree instance number.
 */
#define MSPI_DEVICE_CE_TIMING_DT_INST(inst) MSPI_DEVICE_CE_TIMING_DT(DT_DRV_INST(inst))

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
		.ce                   = MSPI_DEVICE_CE_DT(mspi_dev),                              \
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
		.ce                   = MSPI_DEV_CE_GPIOS_DT_SPEC_GET(mspi_dev),                  \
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
		GPIO_DT_SPEC_GET_BY_IDX_OR(DT_BUS(mspi_dev), ce_gpios,                            \
					   DT_REG_ADDR_RAW(mspi_dev), {})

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


/**
 * @brief Get an array of <tt>struct gpio_dt_spec</tt> from devicetree for an MSPI controller
 *
 * This helper macro check whether <tt>ce_gpios</tt> binding exist first
 * before calling <tt>GPIO_DT_SPEC_GET_BY_IDX</tt> and expand to an array of
 * gpio_dt_spec.
 *
 * @param node_id Devicetree node identifier for the MSPI controller
 * @return an array of gpio_dt_spec struct corresponding with mspi_dev's chip enables
 */
#define MSPI_CE_GPIOS_DT_SPEC_GET(node_id)                                                        \
{                                                                                                 \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, ce_gpios),                                          \
		(DT_FOREACH_PROP_ELEM_SEP(node_id, ce_gpios, GPIO_DT_SPEC_GET_BY_IDX, (,))),      \
		())                                                                               \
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
