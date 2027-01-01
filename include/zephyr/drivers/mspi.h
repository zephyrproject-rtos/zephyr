/*
 * Copyright (c) 2025, Ambiq Micro Inc. <www.ambiq.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup mspi_interface
 * @brief Main header file for MSPI (Multi-bit Serial Peripheral Interface) driver API.
 */

#ifndef ZEPHYR_INCLUDE_MSPI_H_
#define ZEPHYR_INCLUDE_MSPI_H_

#include <errno.h>

#include <zephyr/sys/__assert.h>
#include <zephyr/types.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mspi/devicetree.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Interfaces for Multi-bit Serial Peripheral Interface (MSPI)
 *        controllers.
 * @defgroup mspi_interface MSPI
 *
 * Applications normally use the peripheral driver's subsystem API. The
 * peripheral driver implements the device protocol and serializes operations
 * on that device. The controller driver implements the MSPI API and manages
 * access to the bus across devices. Direct MSPI callers must also handle the
 * peripheral driver's responsibilities.
 *
 * @since 3.7
 * @version 0.11.0
 * @ingroup io_interfaces
 * @{
 */

/**
 * @brief MSPI operational mode
 */
enum mspi_op_mode {
	MSPI_OP_MODE_CONTROLLER     = 0,
	MSPI_OP_MODE_PERIPHERAL     = 1,
};

/**
 * @brief MSPI duplex mode
 */
enum mspi_duplex {
	MSPI_HALF_DUPLEX            = 0,
	MSPI_FULL_DUPLEX            = 1,
};

/**
 * @brief MSPI I/O mode capabilities
 * Postfix like 1_4_4 stands for the number of lines used for
 * command, address and data phases.
 * Mode with no postfix has the same number of lines for all phases.
 */
enum mspi_io_mode {
	MSPI_IO_MODE_SINGLE         = 0,
	MSPI_IO_MODE_DUAL           = 1,
	MSPI_IO_MODE_DUAL_1_1_2     = 2,
	MSPI_IO_MODE_DUAL_1_2_2     = 3,
	MSPI_IO_MODE_QUAD           = 4,
	MSPI_IO_MODE_QUAD_1_1_4     = 5,
	MSPI_IO_MODE_QUAD_1_4_4     = 6,
	MSPI_IO_MODE_OCTAL          = 7,
	MSPI_IO_MODE_OCTAL_1_1_8    = 8,
	MSPI_IO_MODE_OCTAL_1_8_8    = 9,
	MSPI_IO_MODE_HEX            = 10,
	MSPI_IO_MODE_HEX_8_8_16     = 11,
	MSPI_IO_MODE_HEX_8_16_16    = 12,
	MSPI_IO_MODE_MAX,
};

/**
 * @brief MSPI data rate capabilities
 * SINGLE stands for single data rate for all phases.
 * DUAL stands for dual data rate for all phases.
 * S_S_D stands for single data rate for command and address phases but
 * dual data rate for data phase.
 * S_D_D stands for single data rate for command phase but dual data rate
 * for address and data phases.
 */
enum mspi_data_rate {
	MSPI_DATA_RATE_SINGLE       = 0,
	MSPI_DATA_RATE_S_S_D        = 1,
	MSPI_DATA_RATE_S_D_D        = 2,
	MSPI_DATA_RATE_DUAL         = 3,
	MSPI_DATA_RATE_MAX,
};

/**
 * @brief MSPI Polarity & Phase Modes
 */
enum mspi_cpp_mode {
	MSPI_CPP_MODE_0             = 0,
	MSPI_CPP_MODE_1             = 1,
	MSPI_CPP_MODE_2             = 2,
	MSPI_CPP_MODE_3             = 3,
};

/**
 * @brief MSPI Endian
 */
enum mspi_endian {
	MSPI_XFER_LITTLE_ENDIAN     = 0,
	MSPI_XFER_BIG_ENDIAN        = 1,
};

/**
 * @brief MSPI chip enable polarity, using the GPIO active-level encoding.
 */
enum mspi_ce_polarity {
	MSPI_CE_ACTIVE_LOW          = GPIO_ACTIVE_LOW,
	MSPI_CE_ACTIVE_HIGH         = GPIO_ACTIVE_HIGH,
};

/** @brief How the controller selects an MSPI device. */
enum mspi_ce_mode {
	/** The controller drives a dedicated CE output. */
	MSPI_CE_MODE_HARDWARE       = 0,
	/** Software drives the device CE GPIO. */
	MSPI_CE_MODE_GPIO,
};

/**
 * @brief MSPI bus event.
 * This is a  preliminary list of events. I encourage the community
 * to fill it up.
 */
enum mspi_bus_event {
	MSPI_BUS_RESET              = 0,
	MSPI_BUS_ERROR              = 1,
	MSPI_BUS_XFER_COMPLETE      = 2,
	/** @brief When a request or xfer has timed out */
	MSPI_BUS_TIMEOUT            = 3,
	MSPI_BUS_EVENT_MAX,
};

/**
 * @brief MSPI bus event callback mask
 * This is a preliminary list same as mspi_bus_event. I encourage the
 * community to fill it up.
 */
enum mspi_bus_event_cb_mask {
	MSPI_BUS_NO_CB              = 0,
	MSPI_BUS_RESET_CB           = BIT(0),
	MSPI_BUS_ERROR_CB           = BIT(1),
	MSPI_BUS_XFER_COMPLETE_CB   = BIT(2),
	MSPI_BUS_TIMEOUT_CB         = BIT(3),
};

/**
 * @brief MSPI transfer modes
 */
enum mspi_xfer_mode {
	/** @brief The controller moves the data with programmed IO */
	MSPI_PIO,
	/** @brief The controller moves the data with a DMA engine */
	MSPI_DMA,
	/** @brief The controller services the packets through the memory
	 * mapped region set up with mspi_memmap_config().
	 *
	 * Only valid for packets that access the memory array of the
	 * peripheral, and only once memory mapping has been enabled for
	 * that peripheral. Controllers that cannot service the packets
	 * this way return -ENOTSUP without touching the bus, so that the
	 * requester can fall back to MSPI_PIO or MSPI_DMA.
	 */
	MSPI_MEMMAP,
};

/**
 * @brief MSPI transfer priority
 * This is a preliminary list of priorities that are typically used with DMA
 */
enum mspi_xfer_priority {
	MSPI_XFER_PRIORITY_LOW,
	MSPI_XFER_PRIORITY_MEDIUM,
	MSPI_XFER_PRIORITY_HIGH,
};

/**
 * @brief MSPI transfer directions
 */
enum mspi_xfer_direction {
	MSPI_RX,
	MSPI_TX,
};

/**
 * @brief MSPI controller device specific configuration mask
 */
enum mspi_dev_cfg_mask {
	MSPI_DEVICE_CONFIG_NONE         = 0, /**< Reuse the current configuration. */
	MSPI_DEVICE_CONFIG_FREQUENCY    = BIT(1),
	MSPI_DEVICE_CONFIG_IO_MODE      = BIT(2),
	MSPI_DEVICE_CONFIG_DATA_RATE    = BIT(3),
	MSPI_DEVICE_CONFIG_CPP          = BIT(4),
	MSPI_DEVICE_CONFIG_ENDIAN       = BIT(5),
	MSPI_DEVICE_CONFIG_CE_TIMING    = BIT(6), /**< Update all CE timing parameters. */
	MSPI_DEVICE_CONFIG_DQS          = BIT(7),
	MSPI_DEVICE_CONFIG_RX_DUMMY     = BIT(8),
	MSPI_DEVICE_CONFIG_TX_DUMMY     = BIT(9),
	MSPI_DEVICE_CONFIG_READ_CMD     = BIT(10),
	MSPI_DEVICE_CONFIG_WRITE_CMD    = BIT(11),
	MSPI_DEVICE_CONFIG_CMD_LEN      = BIT(12),
	MSPI_DEVICE_CONFIG_ADDR_LEN     = BIT(13),
	MSPI_DEVICE_CONFIG_MEM_BOUND    = BIT(14),
	MSPI_DEVICE_CONFIG_ALL          = GENMASK(14, 1), /**< Required to change CE selection. */
};

/**
 * @brief MSPI memory map access permissions
 */
enum mspi_memmap_permit {
	MSPI_MEMMAP_READ_WRITE     = 0, /**< Allow read/write access to the memory mapped region */
	MSPI_MEMMAP_READ_ONLY      = 1, /**< Allow read only access to the memory mapped region */
};

/**
 * @brief MSPI Configure API
 * @defgroup mspi_configure_api MSPI Configure API
 * @{
 */

/**
 * @brief Stub for timing parameter
 */
enum mspi_timing_param {
	MSPI_TIMING_PARAM_DUMMY
};

/**
 * @brief Stub for struct timing_cfg
 */
struct mspi_timing_cfg {
#ifdef __cplusplus
	/* For C++ compatibility. */
	uint8_t dummy;
#endif
};

/** @brief Chip enable selection and optional GPIO identity. */
struct mspi_ce {
	/** Selects hardware or software control of CE. */
	enum mspi_ce_mode       ce_mode;
	/** Controller CE output in hardware mode. */
	uint8_t                 ce_num;
	/** Active level in hardware mode. */
	enum mspi_ce_polarity   ce_polarity;
	/** GPIO driven in software mode, or used for identification in hardware mode. */
	struct gpio_dt_spec     ce_gpio;
};

/**
 * @brief MSPI device ID
 *
 * The device index and CE selection are fixed for the lifetime of the device.
 * Use the same ID object for all calls in a controller session. Controllers
 * that support reacquisition with @ref MSPI_DEVICE_CONFIG_NONE retain the ID
 * pointer across releases. Keep the ID valid until another device is configured
 * or the controller is reinitialized.
 */
struct mspi_dev_id {
	/** @brief CE selection and optional GPIO identity for this device. */
	struct mspi_ce          ce;
	/** @brief Device index from the devicetree reg property. */
	uint16_t                dev_idx;
};

/**
 * @brief MSPI controller configuration
 */
struct mspi_cfg {
	/** @brief mspi channel number */
	uint8_t                 channel_num;
	/** @brief Configure operation mode */
	enum mspi_op_mode       op_mode;
	/** @brief Configure duplex mode */
	enum mspi_duplex        duplex;
	/** @brief DQS support flag */
	bool                    dqs_support;
	/** @brief Software managed multi peripheral enable */
	bool                    sw_multi_periph;
	/** @brief GPIO chip select lines (optional) */
	struct gpio_dt_spec    *ce_group;
	/** @brief GPIO chip-select line numbers (optional) */
	uint32_t                num_ce_gpios;
	/** @brief Peripheral number from 0 to host controller peripheral limit. */
	uint32_t                num_periph;
	/** @brief Maximum supported frequency in MHz */
	uint32_t                max_freq;
	/** @brief Whether to re-initialize controller */
	bool                    re_init;
};

/**
 * @brief MSPI DT information
 */
struct mspi_dt_spec {
	/** @brief MSPI bus */
	const struct device    *bus;
	/** @brief MSPI hardware specific configuration */
	struct mspi_cfg         config;
};

/** @cond INTERNAL_HIDDEN */
/* All users of mspi_dev_cfg must agree on each field's width. */
#define Z_MSPI_CE_CHECK_WIDTH(node_id, get_delay)                                                 \
	COND_CODE_1(DT_ON_BUS(node_id, mspi),                                                     \
		    (|| (DT_NODE_HAS_STATUS_OKAY(DT_BUS(node_id)) &&                              \
			 get_delay(node_id) > UINT32_MAX)), ())

#define Z_MSPI_CE_WIDE(get_delay)                                                                 \
	(IS_ENABLED(CONFIG_MSPI_CE_TIMING_64BIT) ||                                               \
	 (0 DT_FOREACH_STATUS_OKAY_NODE_VARGS(Z_MSPI_CE_CHECK_WIDTH, get_delay)))
/** @endcond */

/**
 * @brief Chip enable timing requirements of an MSPI device.
 *
 * The fields follow the order of the @c mspi-ce-timing devicetree cells so the
 * two representations stay easy to compare. A zero value for any field
 * indicates that the controller should disable the corresponding timing.
 * Each field is independent. Support depends on the controller and transfer
 * mode. Round minimum delays up to the available resolution.
 * A driver may warn and retain fixed timings.
 *
 * Hardware and GPIO CE use the same units. A change of CE requires
 * @ref MSPI_DEVICE_CONFIG_ALL, which includes the new device's timing.
 *
 * Each minimum uses 32 bits unless an enabled device needs a larger value
 * or @kconfig{CONFIG_MSPI_CE_TIMING_64BIT} is enabled.
 */
struct mspi_ce_timing {
	/** Minimum time in picoseconds from CE assertion to the first clock edge. */
#if Z_MSPI_CE_WIDE(MSPI_CE_SETUP_DT)
	uint64_t t_ce_setup;
#else
	uint32_t t_ce_setup;
#endif
	/** Minimum time in picoseconds from the last clock edge to CE deassertion. */
#if Z_MSPI_CE_WIDE(MSPI_CE_HOLD_DT)
	uint64_t t_ce_hold;
#else
	uint32_t t_ce_hold;
#endif
	/** Minimum time in picoseconds between deassertion and the next assertion. */
#if Z_MSPI_CE_WIDE(MSPI_CE_MIN_INACTIVE_DT)
	uint64_t t_ce_min_inact;
#else
	uint32_t t_ce_min_inact;
#endif
	/** Maximum active time in microseconds before a transfer must be split. */
	uint32_t t_ce_max_act;
};

#undef Z_MSPI_CE_WIDE
#undef Z_MSPI_CE_CHECK_WIDTH

/**
 * @brief MSPI controller device specific configuration
 */
struct mspi_dev_cfg {
	/** @brief Configure frequency */
	uint32_t                freq;
	/** @brief Configure I/O mode */
	enum mspi_io_mode       io_mode;
	/** @brief Configure data rate */
	enum mspi_data_rate     data_rate;
	/** @brief Configure clock polarity and phase */
	enum mspi_cpp_mode      cpp;
	/** @brief Configure transfer endian */
	enum mspi_endian        endian;
	/** @brief Configure DQS mode */
	bool                    dqs_enable;
	/** @brief Configure number of clock cycles between
	 * addr and data in RX direction
	 */
	uint16_t                rx_dummy;
	/** @brief Configure number of clock cycles between
	 * addr and data in TX direction
	 */
	uint16_t                tx_dummy;
	/** @brief Configure read command       */
	uint32_t                read_cmd;
	/** @brief Configure write command      */
	uint32_t                write_cmd;
	/** @brief Configure command length     */
	uint8_t                 cmd_length;
	/** @brief Configure address length     */
	uint8_t                 addr_length;
	/** @brief Configure memory boundary    */
	uint32_t                mem_boundary;
	/** @brief Device CE timing requirements. */
	struct mspi_ce_timing   ce_timing;
};

/**
 * @brief MSPI controller memory map configuration
 */
struct mspi_memmap_cfg {
	/** @brief Memory map enable */
	bool                    enable;
	/** @brief Memory map region start address =
	 * hardware default + address offset
	 */
	uint32_t                address_offset;
	/** @brief Memory map region size */
	uint32_t                size;
	/** @brief Memory map access permission */
	enum mspi_memmap_permit permission;
};

/**
 * @brief MSPI controller scramble configuration
 */
struct mspi_scramble_cfg {
	/** @brief scramble enable */
	bool                    enable;
	/** @brief scramble region start address =
	 * hardware default + address offset
	 */
	uint32_t                address_offset;
	/** @brief scramble region size */
	uint32_t                size;
};

/** @} */

/**
 * @brief MSPI Transfer API
 * @defgroup mspi_transfer_api MSPI Transfer API
 * @{
 */

/**
 * @brief MSPI peripheral xfer packet format
 */
struct mspi_xfer_packet {
	/** @brief  Direction (Transmit/Receive) */
	enum mspi_xfer_direction    dir;
	/** @brief  Bus event callback masks     */
	enum mspi_bus_event_cb_mask cb_mask;
	/** @brief  Transfer command             */
	uint32_t                    cmd;
	/** @brief  Transfer Address             */
	uint32_t                    address;
	/** @brief  Number of bytes to transfer  */
	uint32_t                    num_bytes;
	/** @brief  Data Buffer                  */
	uint8_t                     *data_buf;
};

/**
 * @brief MSPI peripheral xfer format
 * This includes transfer related settings that may
 * require configuring the hardware.
 */
struct mspi_xfer {
	/** @brief  Async or sync transfer       */
	bool                        async;
	/** @brief  Transfer Mode                */
	enum mspi_xfer_mode         xfer_mode;
	/** @brief  Configure TX dummy cycles    */
	uint16_t                    tx_dummy;
	/** @brief  Configure RX dummy cycles    */
	uint16_t                    rx_dummy;
	/** @brief  Configure command length     */
	uint8_t                     cmd_length;
	/** @brief  Configure address length     */
	uint8_t                     addr_length;
	/** @brief  Hold CE active after xfer    */
	bool                        hold_ce;
	/** @brief  MSPI transfer priority       */
	enum mspi_xfer_priority     priority;
	/** @brief  Transfer packets             */
	const struct mspi_xfer_packet *packets;
	/** @brief  Number of transfer packets   */
	uint32_t                    num_packet;
	/** @brief  Transfer timeout value(ms)   */
	uint32_t                    timeout;
};

/** @} */

/**
 * @brief MSPI callback API
 * @defgroup mspi_callback_api MSPI callback API
 * @{
 */

/**
 * @brief MSPI event data
 */
struct mspi_event_data {
	/** @brief Pointer to the bus controller */
	const struct device         *controller;
	/** @brief Pointer to the peripheral device ID */
	const struct mspi_dev_id    *dev_id;
	/** @brief Pointer to a transfer packet */
	const struct mspi_xfer_packet *packet;
	/** @brief MSPI event status */
	uint32_t                    status;
	/** @brief Packet index */
	uint32_t                    packet_idx;
};

/**
 * @brief MSPI event
 */
struct mspi_event {
	/** Event type */
	enum mspi_bus_event         evt_type;
	/** Data associated to the event */
	struct mspi_event_data      evt_data;
};

/**
 * @brief MSPI callback context
 */
struct mspi_callback_context {
	/** @brief MSPI event  */
	struct mspi_event           mspi_evt;
	/** @brief user defined context */
	void                        *ctx;
};

/**
 * @brief Define the application callback handler function signature.
 *
 * @param mspi_cb_ctx Pointer to the MSPI callback context
 *
 */
typedef void (*mspi_callback_handler_t)(struct mspi_callback_context *mspi_cb_ctx, ...);

/** @} */

/**
 * @def_driverbackendgroup{MSPI,mspi_interface}
 * @{
 */

/**
 * @brief Configure an MSPI controller.
 * See mspi_config() for argument description.
 */
typedef int (*mspi_api_config)(const struct mspi_dt_spec *spec);

/**
 * @brief Configure an MSPI controller with device specific parameters.
 * See mspi_dev_config() for argument description.
 */
typedef int (*mspi_api_dev_config)(const struct device *controller,
				   const struct mspi_dev_id *dev_id,
				   const enum mspi_dev_cfg_mask param_mask,
				   const struct mspi_dev_cfg *cfg);

/**
 * @brief Query to see if it a channel is ready.
 * See mspi_get_channel_status() for argument description.
 */
typedef int (*mspi_api_get_channel_status)(const struct device *controller, uint8_t ch);

/**
 * @brief Transfer request over MSPI.
 * See mspi_transceive() for argument description.
 */
typedef int (*mspi_api_transceive)(const struct device *controller,
				   const struct mspi_dev_id *dev_id,
				   const struct mspi_xfer *req);

/**
 * @brief Register the mspi callback functions.
 * See mspi_register_callback() for argument description.
 */
typedef int (*mspi_api_register_callback)(const struct device *controller,
					  const struct mspi_dev_id *dev_id,
					  const enum mspi_bus_event evt_type,
					  mspi_callback_handler_t cb,
					  struct mspi_callback_context *ctx);

/**
 * @brief Configure MSPI memory map settings.
 * See mspi_memmap_config() for argument description.
 */
typedef int (*mspi_api_memmap_config)(const struct device *controller,
				      const struct mspi_dev_id *dev_id,
				      const struct mspi_memmap_cfg *memmap_cfg);

/**
 * @brief Configure MSPI scrambling settings.
 * See mspi_scramble_config() for argument description.
 */
typedef int (*mspi_api_scramble_config)(const struct device *controller,
					const struct mspi_dev_id *dev_id,
					const struct mspi_scramble_cfg *scramble_cfg);

/**
 * @brief Configure MSPI timing settings.
 * See mspi_timing_config() for argument description.
 */
typedef int (*mspi_api_timing_config)(const struct device *controller,
				      const struct mspi_dev_id *dev_id, const uint32_t param_mask,
				      void *timing_cfg);

/**
 * @driver_ops{MSPI}
 */
__subsystem struct mspi_driver_api {
	/** @driver_ops_mandatory @copybrief mspi_config */
	mspi_api_config                config;
	/** @driver_ops_mandatory @copybrief mspi_dev_config */
	mspi_api_dev_config            dev_config;
	/** @driver_ops_mandatory @copybrief mspi_get_channel_status */
	mspi_api_get_channel_status    get_channel_status;
	/** @driver_ops_optional @copybrief mspi_transceive */
	mspi_api_transceive            transceive;
	/** @driver_ops_optional @copybrief mspi_register_callback */
	mspi_api_register_callback     register_callback;
	/** @driver_ops_optional @copybrief mspi_memmap_config */
	mspi_api_memmap_config         memmap_config;
	/** @driver_ops_optional @copybrief mspi_scramble_config */
	mspi_api_scramble_config       scramble_config;
	/** @driver_ops_optional @copybrief mspi_timing_config */
	mspi_api_timing_config         timing_config;
};

/** @} */

/**
 * @addtogroup mspi_configure_api
 * @{
 */

/**
 * @brief Configure an MSPI controller.
 *
 * This routine provides a generic interface to override MSPI controller
 * capabilities.
 *
 * In the controller driver, one may implement this API to initialize or
 * re-initialize their controller hardware. Additional SoC platform specific
 * settings that are not in struct mspi_cfg may be added to one's own
 * binding(xxx,mspi-controller.yaml) so that one may derive the settings from
 * DTS and configure it in this API. In general, these settings should not
 * change during run-time. The bindings for @see mspi_cfg can be found in
 * mspi-controller.yaml.
 *
 * @param spec Pointer to MSPI DT information.
 *
 * @retval 0 If successful.
 * @retval -EIO General input / output error, failed to configure device.
 * @retval -EINVAL invalid capabilities, failed to configure device.
 * @retval -ENOTSUP capability not supported by MSPI peripheral.
 */
__syscall int mspi_config(const struct mspi_dt_spec *spec);

static inline int z_impl_mspi_config(const struct mspi_dt_spec *spec)
{
	return DEVICE_API_GET(mspi, spec->bus)->config(spec);
}

/**
 * @brief Configure an MSPI controller with device specific parameters.
 *
 * The peripheral driver serializes access to the device from this call
 * through the transfers and bus release with mspi_get_channel_status().
 * A controller may treat calls with the same @p dev_id as part of one
 * operation, even when they come from different threads.
 *
 * To change the CE selected by @p dev_id, use @ref MSPI_DEVICE_CONFIG_ALL
 * with the complete settings in @p cfg, even if the settings are identical.
 * A supported partial mask may be used only when the selected CE is unchanged.
 * @ref MSPI_DEVICE_CONFIG_NONE leaves the selection and settings unchanged
 * while @p dev_id holds the bus.
 *
 * When software multiperipheral switching is enabled, the peripheral driver
 * must use @ref MSPI_DEVICE_CONFIG_ALL to reacquire the bus. Otherwise it
 * passes @ref MSPI_DEVICE_CONFIG_NONE with the same ID object it acquired with.
 *
 * A controller returns -ESTALE for @ref MSPI_DEVICE_CONFIG_NONE only when
 * @p dev_id is not the device it has configured. While a peripheral driver
 * holds the bus it also owns the device lock, so no other device can
 * reconfigure the controller in between. -ESTALE therefore means the caller
 * was not holding the bus, or used a different ID object than the one it
 * acquired with. It is a caller error, not a state to recover from.
 *
 * Controllers that support software switching select the device in this call.
 * The implementation may also support individual parameter configurations
 * specified by @see mspi_dev_cfg_mask.
 * The settings within @see mspi_dev_cfg don't typically change once the mode
 * of operation is determined after the device initialization.
 * The bindings for @see mspi_dev_cfg can be found in mspi-device.yaml.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param dev_id Pointer to the device ID structure from a device.
 * @param param_mask Fields of @p cfg to apply.
 * @param cfg Device settings, or NULL for @ref MSPI_DEVICE_CONFIG_NONE.
 *
 * @retval 0 If successful.
 * @retval -EIO General input / output error, failed to configure device.
 * @retval -EINVAL invalid capabilities, failed to configure device, or a
 *         partial @p param_mask was used while changing the selected device.
 * @retval -ENOTSUP capability not supported by MSPI peripheral.
 * @retval -ESTALE @ref MSPI_DEVICE_CONFIG_NONE was used but @p dev_id is not
 *         the device the controller has configured. The caller was not holding
 *         the bus, or used a different ID object than it acquired with.
 */
__syscall int mspi_dev_config(const struct device *controller,
			      const struct mspi_dev_id *dev_id,
			      const enum mspi_dev_cfg_mask param_mask,
			      const struct mspi_dev_cfg *cfg);

static inline int z_impl_mspi_dev_config(const struct device *controller,
					 const struct mspi_dev_id *dev_id,
					 const enum mspi_dev_cfg_mask param_mask,
					 const struct mspi_dev_cfg *cfg)
{
	return DEVICE_API_GET(mspi, controller)->dev_config(controller, dev_id, param_mask, cfg);
}

/**
 * @brief Check channel status and release the bus when ready.
 *
 * After completing the transfers for one operation, the peripheral driver
 * calls this function before allowing another caller to use the device.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param ch the MSPI channel for which status is to be retrieved.
 *
 * @retval 0 The channel is ready.
 * @retval -EBUSY The channel is busy.
 */
__syscall int mspi_get_channel_status(const struct device *controller, uint8_t ch);

static inline int z_impl_mspi_get_channel_status(const struct device *controller, uint8_t ch)
{
	return DEVICE_API_GET(mspi, controller)->get_channel_status(controller, ch);
}

/** @} */

/**
 * @addtogroup mspi_transfer_api
 * @{
 */

/**
 * @brief Transfer request over MSPI.
 *
 * This routines provides a generic interface to transfer a request
 * synchronously/asynchronously.
 *
 * The @see mspi_xfer allows for dynamically changing the transfer related
 * settings once the mode of operation is determined and configured.
 * The API supports bulk transfers with different starting addresses and sizes
 * with @see mspi_xfer_packet. However, it is up to the controller
 * implementation whether to support scatter IO and callback management.
 * The controller can determine which user callback to trigger based on
 * @see mspi_bus_event_cb_mask upon completion of each async/sync transfer
 * if the callback had been registered. Or not to trigger any callback at all
 * with MSPI_BUS_NO_CB even if the callbacks are already registered.
 *
 * When @see mspi_xfer requests MSPI_MEMMAP, the packets are to be serviced
 * through the memory mapped region set up with mspi_memmap_config(). This is
 * an optional capability, so the requester should be prepared to repeat the
 * transfer with MSPI_PIO or MSPI_DMA when -ENOTSUP is returned.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param dev_id Pointer to the device ID structure from a device.
 * @param req Content of the request and request specific settings.
 *
 * @retval 0 If successful.
 * @retval -ENOTSUP requested transfer mode not supported by the controller.
 * @retval -EIO General input / output error, failed to send over the bus.
 */
__syscall int mspi_transceive(const struct device *controller,
			      const struct mspi_dev_id *dev_id,
			      const struct mspi_xfer *req);

static inline int z_impl_mspi_transceive(const struct device *controller,
					 const struct mspi_dev_id *dev_id,
					 const struct mspi_xfer *req)
{
	const struct mspi_driver_api *api = DEVICE_API_GET(mspi, controller);

	if (!api->transceive) {
		return -ENOTSUP;
	}

	return api->transceive(controller, dev_id, req);
}

/**
 * @brief Transfer data over MSPI without command or address phases.
 *
 * Convenience wrapper over mspi_transceive() for transfers that consist
 * of a data phase only. It builds the @ref mspi_xfer from caller-owned
 * packets and enforces the data-only contract
 * (@ref mspi_xfer.cmd_length and @ref mspi_xfer.addr_length
 * are 0). @ref mspi_xfer_packet.cmd and @ref mspi_xfer_packet.address
 * are ignored by the driver.
 *
 * This is the intended transfer call where the hardware cannot distinguish
 * a command byte from a data byte and only @ref mspi_xfer_packet.dir,
 * @ref mspi_xfer_packet.num_bytes and @ref mspi_xfer_packet.data_buf
 * are significant. It may equally be used by a controller for
 * data-only transactions.
 *
 * The packets remain caller owned and must stay valid until the
 * transfer completes when @p async is true.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param dev_id Pointer to the device ID structure from a device.
 * @param packets Transfer packets.
 * @param num_packet Number of transfer packets.
 * @param xfer_mode Transfer mode (PIO/DMA).
 * @param async Async or sync transfer.
 * @param timeout Transfer timeout value(ms).
 *
 * @retval 0 If successful.
 * @retval -ENOTSUP
 * @retval -EIO General input / output error, failed to send over the bus.
 */
static inline int mspi_transceive_data_only(const struct device *controller,
					    const struct mspi_dev_id *dev_id,
					    const struct mspi_xfer_packet *packets,
					    uint32_t num_packet,
					    enum mspi_xfer_mode xfer_mode,
					    bool async,
					    uint32_t timeout)
{
	struct mspi_xfer xfer = {
		.async       = async,
		.xfer_mode   = xfer_mode,
		.cmd_length  = 0,
		.addr_length = 0,
		.packets     = packets,
		.num_packet  = num_packet,
		.timeout     = timeout,
	};

	return mspi_transceive(controller, dev_id, &xfer);
}

/** @} */

/**
 * @addtogroup mspi_configure_api
 * @{
 */

/**
 * @brief Configure MSPI memory map settings.
 *
 * This routine provides a generic interface to configure the memory map feature.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param dev_id Pointer to the device ID structure from a device.
 * @param cfg The controller memory map configuration for MSPI.
 *
 * @retval 0 If successful.
 * @retval -EIO General input / output error, failed to configure device.
 * @retval -EINVAL invalid capabilities, failed to configure device.
 * @retval -ENOTSUP capability not supported by MSPI peripheral.
 */
__syscall int mspi_memmap_config(const struct device *controller,
				 const struct mspi_dev_id *dev_id,
				 const struct mspi_memmap_cfg *cfg);

static inline int z_impl_mspi_memmap_config(const struct device *controller,
					    const struct mspi_dev_id *dev_id,
					    const struct mspi_memmap_cfg *cfg)
{
	const struct mspi_driver_api *api = DEVICE_API_GET(mspi, controller);

	if (!api->memmap_config) {
		return -ENOTSUP;
	}

	return api->memmap_config(controller, dev_id, cfg);
}

/**
 * @brief Configure MSPI scrambling settings.
 *
 * This routine provides a generic interface to configure the scrambling
 * feature.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param dev_id Pointer to the device ID structure from a device.
 * @param cfg The controller scramble configuration for MSPI.
 *
 * @retval 0 If successful.
 * @retval -EIO General input / output error, failed to configure device.
 * @retval -EINVAL invalid capabilities, failed to configure device.
 * @retval -ENOTSUP capability not supported by MSPI peripheral.
 */
__syscall int mspi_scramble_config(const struct device *controller,
				   const struct mspi_dev_id *dev_id,
				   const struct mspi_scramble_cfg *cfg);

static inline int z_impl_mspi_scramble_config(const struct device *controller,
					      const struct mspi_dev_id *dev_id,
					      const struct mspi_scramble_cfg *cfg)
{
	const struct mspi_driver_api *api = DEVICE_API_GET(mspi, controller);

	if (!api->scramble_config) {
		return -ENOTSUP;
	}

	return api->scramble_config(controller, dev_id, cfg);
}

/**
 * @brief Configure MSPI timing settings.
 *
 * This routine provides a generic interface to configure MSPI controller
 * timing if necessary.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param dev_id Pointer to the device ID structure from a device.
 * @param param_mask The macro definition of what should be configured in cfg.
 * @param cfg The controller timing configuration for MSPI.
 *
 * @retval 0 If successful.
 * @retval -EIO General input / output error, failed to configure device.
 * @retval -EINVAL invalid capabilities, failed to configure device.
 * @retval -ENOTSUP capability not supported by MSPI peripheral.
 */
__syscall int mspi_timing_config(const struct device *controller,
				 const struct mspi_dev_id *dev_id,
				 const uint32_t param_mask, void *cfg);

static inline int z_impl_mspi_timing_config(const struct device *controller,
					    const struct mspi_dev_id *dev_id,
					    const uint32_t param_mask, void *cfg)
{
	const struct mspi_driver_api *api = DEVICE_API_GET(mspi, controller);

	if (!api->timing_config) {
		return -ENOTSUP;
	}

	return api->timing_config(controller, dev_id, param_mask, cfg);
}

/** @} */

/**
 * @addtogroup mspi_callback_api
 * @{
 */

/**
 * @brief Register the mspi callback functions.
 *
 * This routines provides a generic interface to register mspi callback functions.
 * In generally it should be called before mspi_transceive.
 *
 * @param controller Pointer to the device structure for the driver instance.
 * @param dev_id Pointer to the device ID structure from a device.
 * @param evt_type The event type associated the callback.
 * @param cb Pointer to the user implemented callback function.
 * @param ctx Pointer to the callback context.
 *
 * @retval 0 If successful.
 * @retval -ENOTSUP
 */
static inline int mspi_register_callback(const struct device *controller,
					 const struct mspi_dev_id *dev_id,
					 const enum mspi_bus_event evt_type,
					 mspi_callback_handler_t cb,
					 struct mspi_callback_context *ctx)
{
	const struct mspi_driver_api *api = DEVICE_API_GET(mspi, controller);

	if (!api->register_callback) {
		return -ENOTSUP;
	}

	return api->register_callback(controller, dev_id, evt_type, cb, ctx);
}

/** @} */

#ifdef __cplusplus
}
#endif

/**
 * @addtogroup mspi_util
 * @{
 */
#include <zephyr/sys/util_macro.h>

/**
 * @brief Declare the optional memory map config in peripheral driver.
 */
#define MSPI_MEMMAP_CFG_STRUCT_DECLARE(_name)                                                     \
	IF_ENABLED(CONFIG_MSPI_MEMMAP, (struct mspi_memmap_cfg _name;))

/**
 * @brief Declare the optional memory map base address in peripheral driver.
 */
#define MSPI_MEMMAP_BASE_ADDR_DECLARE(_name)                                                      \
	IF_ENABLED(CONFIG_MSPI_MEMMAP, (uint32_t _name;))

/**
 * @brief Declare the optional scramble config in peripheral driver.
 */
#define MSPI_SCRAMBLE_CFG_STRUCT_DECLARE(_name)                                                   \
	IF_ENABLED(CONFIG_MSPI_SCRAMBLE, (struct mspi_scramble_cfg _name;))

/**
 * @brief Declare the optional timing config in peripheral driver.
 */
#define MSPI_TIMING_CFG_STRUCT_DECLARE(_name)                                                     \
	IF_ENABLED(CONFIG_MSPI_TIMING, (mspi_timing_cfg _name;))

/**
 * @brief Declare the optional timing parameter in peripheral driver.
 */
#define MSPI_TIMING_PARAM_DECLARE(_name)                                                          \
	IF_ENABLED(CONFIG_MSPI_TIMING, (mspi_timing_param _name;))

/**
 * @brief Initialize the optional config structure in peripheral driver.
 */
#define MSPI_OPTIONAL_CFG_STRUCT_INIT(code, _name, _object)                                       \
	IF_ENABLED(code, (._name = _object,))

/**
 * @brief Initialize the optional memory map base address in peripheral driver.
 */
#define MSPI_MEMMAP_BASE_ADDR_INIT(_name, _bus)                                                   \
	IF_ENABLED(CONFIG_MSPI_MEMMAP, (._name = DT_REG_ADDR_BY_IDX(_bus, 1),))

/** @} */

/**
 * @}
 */
#include <zephyr/syscalls/mspi.h>
#endif /* ZEPHYR_INCLUDE_MSPI_H_ */
