/*
 * Copyright (c) 2022 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief USB host controller (UHC) driver API
 */

#ifndef ZEPHYR_INCLUDE_UHC_H
#define ZEPHYR_INCLUDE_UHC_H

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/net_buf.h>
#include <zephyr/drivers/usb/usb_buf.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/ref.h>

/**
 * @brief USB host controller (UHC) driver API
 * @defgroup uhc_api USB Host Controller
 * @ingroup usb_interfaces
 * @since 3.3
 * @version 0.1.1
 * @{
 */

/** USB device state */
enum usb_device_state {
	USB_STATE_NOTCONNECTED,
	USB_STATE_DEFAULT,
	USB_STATE_ADDRESSED,
	USB_STATE_CONFIGURED,
};

/**
 * @brief USB endpoint recovery reason (host-visible)
 *
 * Identifies the USB-level event that required host-controller recovery
 * for an endpoint pipe.
 */
enum uhc_ep_recovery_reason {
	/** CLEAR_FEATURE(ENDPOINT_HALT) completed on the endpoint */
	UHC_EP_RECOVERY_CLEAR_HALT,
	/** Class transport reset completed (e.g. BOT reset) after halt clear */
	UHC_EP_RECOVERY_TRANSPORT_RESET,
};

/**
 * @brief USB device operating speed
 */
enum usb_device_speed {
	/** Device is probably not connected */
	USB_SPEED_UNKNOWN,
	/** Low speed */
	USB_SPEED_SPEED_LS,
	/** Full speed */
	USB_SPEED_SPEED_FS,
	/** High speed */
	USB_SPEED_SPEED_HS,
	/** Super speed */
	USB_SPEED_SPEED_SS,
};

#define UHC_INTERFACES_MAX 32

struct usb_host_interface {
	/** Pointer to the interface descriptor */
	struct usb_desc_header *dhp;
	/** Pointer to the association interface descriptor, if any */
	struct usb_association_descriptor *iad;
	/** Alternate setting selected for this interface */
	uint8_t alternate;
};

struct usb_host_ep {
	/** Pointer to the endpoint descriptor */
	struct usb_ep_descriptor *desc;
};

/**
 * Host representation of a USB device
 */
struct usb_device {
	/** dlist node */
	sys_dnode_t node;
	/** An opaque pointer to the host context to which this device belongs */
	void *ctx;
	/** Device mutex */
	struct k_mutex mutex;
	/** USB device descriptor */
	struct usb_device_descriptor dev_desc;
	/** Device state */
	enum usb_device_state state;
	/** Device speed */
	enum usb_device_speed speed;
	/** Actual active device configuration */
	uint8_t actual_cfg;
	/** Device address */
	uint8_t addr;
	/** HCD opaque per-device binding; 0 until the controller claims the device */
	uint8_t slot_id;
	/** Pointer to actual device configuration descriptor */
	void *cfg_desc;
	/** Bytes allocated/received for @a cfg_desc (0 if unset) */
	size_t cfg_desc_len;
	/** Host Core lifecycle flags (disconnect teardown rejects new device operations). */
	atomic_t lifecycle;
	/** Active Host Core operations retaining this device (transfers, ch9, reset). */
	atomic_t active_ops;
	/** Posted when @a active_ops drops to zero during disconnect drain. */
	struct k_sem ops_drained;
	/** Pointers to device interfaces */
	struct usb_host_interface ifaces[UHC_INTERFACES_MAX + 1];
	/** Pointers to device OUT endpoints */
	struct usb_host_ep ep_out[16];
	/** Pointers to device IN endpoints */
	struct usb_host_ep ep_in[16];
	/** Pointer to the hub to which this device is connected */
	struct usb_device *hub;
	/** Device's hub Think Time */
	uint16_t tt;
	/** Device's hub port */
	uint8_t hub_port;
	/** Device's level (root device = 1) */
	uint8_t level;
};

/**
 * @brief USB control transfer stage
 */
enum uhc_control_stage {
	UHC_CONTROL_STAGE_SETUP = 0,
	UHC_CONTROL_STAGE_DATA,
	UHC_CONTROL_STAGE_STATUS,
};

/**
 * UHC endpoint buffer info
 *
 * This structure is mandatory for all UHC request.
 * It contains the meta data about the request and FIFOs
 * to store net_buf structures for each request.
 *
 * The members of this structure should not be used
 * directly by a higher layer (host stack).
 */
struct uhc_transfer {
	/** dlist node */
	sys_dnode_t node;
	/** Reference count */
	struct sys_ref ref;
	/** Control transfer setup packet */
	__aligned(USB_BUF_ALIGN) uint8_t setup_pkt[USB_BUF_ROUND_UP(8)];
	/** Transfer data buffer */
	struct net_buf *buf;
	/** Endpoint to which request is associated */
	uint8_t ep;
	/** Endpoint type */
	uint8_t type;
	/** Maximum packet size */
	uint16_t mps;
	/** Interval, used for periodic transfers only */
	uint16_t interval;
	/** Start frame, used for periodic transfers only */
	uint16_t start_frame;
	/** Flag marks request buffer is queued */
	unsigned int queued : 1;
	/** Control stage status, up to the driver to use it or not */
	unsigned int stage : 2;
	/**
	 * The status stage of the control transfer will be omitted.
	 * This flag is optional and is mainly used for testing.
	 */
	unsigned int no_status : 1;
	/** Pointer to USB device */
	struct usb_device *udev;
	/** Pointer to transfer completion callback (opaque for the UHC) */
	void *cb;
	/** Pointer to completion callback private data */
	void *priv;
	/** Transfer result, 0 on success, other values on error */
	int err;
};

/**
 * @brief USB host controller event types
 */
enum uhc_event_type {
	/** Low speed device connected */
	UHC_EVT_DEV_CONNECTED_LS,
	/** Full speed device connected */
	UHC_EVT_DEV_CONNECTED_FS,
	/** High speed device connected */
	UHC_EVT_DEV_CONNECTED_HS,
	/** SuperSpeed device connected */
	UHC_EVT_DEV_CONNECTED_SS,
	/** Device (peripheral) removed */
	UHC_EVT_DEV_REMOVED,
	/** Bus reset operation finished */
	UHC_EVT_RESETED,
	/** Bus suspend operation finished */
	UHC_EVT_SUSPENDED,
	/** Bus resume operation finished */
	UHC_EVT_RESUMED,
	/** Remote wakeup signal */
	UHC_EVT_RWUP,
	/** Endpoint request result event */
	UHC_EVT_EP_REQUEST,
	/**
	 * Non-correctable error event, requires attention from higher
	 * levels or application.
	 */
	UHC_EVT_ERROR,
};

/**
 * USB host controller event
 *
 * Common structure for all events that originate from
 * the UHC driver and are passed to higher layer using
 * message queue and a callback (uhc_event_cb_t) provided
 * by higher layer during controller initialization (uhc_init).
 */
struct uhc_event {
	/** slist node for the message queue */
	sys_snode_t node;
	/** Event type */
	enum uhc_event_type type;
	union {
		/** Event status value, if any */
		int status;
		/** Pointer to request used only for UHC_EVT_EP_REQUEST */
		struct uhc_transfer *xfer;
	};
	/** Pointer to controller's device struct */
	const struct device *dev;
	/**
	 * Physical root hub port (1-based) for connect/remove events on this
	 * controller. @c 0 means unknown or not applicable (legacy event
	 * submission via :c:func:`uhc_submit_event`). The common layer does not
	 * remap @c 0 to port 1; the USB host stack interprets unknown ports.
	 */
	uint8_t port;
};

/**
 * @brief Callback to submit UHC event to higher layer.
 *
 * At the higher level, the event is to be inserted into a message queue.
 *
 * @param[in] dev      Pointer to device struct of the driver instance
 * @param[in] event    Point to event structure
 *
 * @return 0 on success, all other values should be treated as error.
 */
typedef int (*uhc_event_cb_t)(const struct device *dev,
			      const struct uhc_event *const event);

/**
 * USB host controller capabilities
 *
 * This structure is mainly intended for the USB host stack.
 */
struct uhc_device_caps {
	/** USB high speed capable controller */
	uint32_t hs : 1;
};

/**
 * Controller is initialized by uhc_init()
 */
#define UHC_STATUS_INITIALIZED		0
/**
 * Controller is enabled and all API functions are available
 */
#define UHC_STATUS_ENABLED		1

/**
 * Common UHC driver data structure
 *
 * Mandatory structure for each UHC controller driver.
 * To be implemented as device's private data (device->data).
 */
struct uhc_data {
	/** Controller capabilities */
	struct uhc_device_caps caps;
	/** Driver access mutex */
	struct k_mutex mutex;
	/** dlist for control transfers */
	sys_dlist_t ctrl_xfers;
	/** dlist for bulk transfers */
	sys_dlist_t bulk_xfers;
	/** Callback to submit an UHC event to upper layer */
	uhc_event_cb_t event_cb;
	/** Opaque pointer to store higher layer context */
	const void *event_ctx;
	/** USB host controller status */
	atomic_t status;
	/** Driver private data */
	void *priv;
};

/**
 * @brief Checks whether the controller is initialized.
 *
 * @param[in] dev      Pointer to device struct of the driver instance
 *
 * @return true if controller is initialized, false otherwise
 */
static inline bool uhc_is_initialized(const struct device *dev)
{
	struct uhc_data *data = dev->data;

	return atomic_test_bit(&data->status, UHC_STATUS_INITIALIZED);
}

/**
 * @brief Checks whether the controller is enabled.
 *
 * @param[in] dev      Pointer to device struct of the driver instance
 *
 * @return true if controller is enabled, false otherwise
 */
static inline bool uhc_is_enabled(const struct device *dev)
{
	struct uhc_data *data = dev->data;

	return atomic_test_bit(&data->status, UHC_STATUS_ENABLED);
}

/**
 * @cond INTERNAL_HIDDEN
 */
__subsystem struct uhc_driver_api {
	int (*lock)(const struct device *dev);
	int (*unlock)(const struct device *dev);

	int (*init)(const struct device *dev);
	int (*enable)(const struct device *dev);
	int (*disable)(const struct device *dev);
	int (*shutdown)(const struct device *dev);

	int (*bus_reset)(const struct device *dev);
	int (*sof_enable)(const struct device *dev);
	int (*bus_suspend)(const struct device *dev);
	int (*bus_resume)(const struct device *dev);

	int (*ep_enqueue)(const struct device *dev, struct uhc_transfer *const xfer);
	int (*ep_dequeue)(const struct device *dev, struct uhc_transfer *const xfer);
	/**
	 * Optional: commit active endpoint state for @a udev.
	 *
	 * Invoked when the host stack has finished building the active endpoint
	 * set (for example after SET_CONFIGURATION or SET_INTERFACE). The HCD
	 * programs hardware and must return success only when endpoints are ready
	 * for transfer. NULL is a successful no-op for legacy HCDs.
	 */
	int (*endpoints_commit)(const struct device *dev, struct usb_device *udev);
	/**
	 * Optional: recover an endpoint after a USB-level recovery action.
	 *
	 * Return 0 only when @a ep is ready for a new transfer. NULL is success.
	 */
	int (*endpoint_recover)(const struct device *dev, struct usb_device *udev, uint8_t ep,
				enum uhc_ep_recovery_reason reason);
	/**
	 * Optional: allocate controller resources for @a udev.
	 *
	 * Root devices: called before @ref uhc_bus_reset. Hub-tier children:
	 * called after hub port reset (no root bus reset). NULL is success.
	 */
	int (*device_alloc)(const struct device *dev, struct usb_device *udev);
	/**
	 * Optional: perform controller-managed USB addressing.
	 *
	 * On success writes the wire address to @a assigned_addr. NULL returns
	 * @c -ENOTSUP so the host stack uses Chapter 9 SET_ADDRESS.
	 */
	int (*device_address)(const struct device *dev, struct usb_device *udev,
			      uint8_t *assigned_addr);
	/**
	 * Optional: release controller resources for @a udev (disconnect).
	 *
	 * No-op success when no private state exists. Must be safe to call
	 * repeatedly.
	 */
	int (*device_free)(const struct device *dev, struct usb_device *udev);
	/**
	 * Optional: physical root-port reset for root-tier @a udev.
	 *
	 * Invoked only from @ref uhc_root_default_state_reset while the controller
	 * lock is held. Must not allocate device resources or start Chapter 9
	 * transfers. NULL with @a device_prepare also NULL uses @a bus_reset for
	 * the full transition.
	 */
	int (*root_port_reset)(const struct device *dev, struct usb_device *udev);
	/**
	 * Optional: prepare HCD default control endpoint state for @a udev.
	 *
	 * Invoked only after a successful @a root_port_reset from
	 * @ref uhc_root_default_state_reset while the controller lock is held.
	 * Root-tier devices only; not used for hub-tier enumeration.
	 */
	int (*device_prepare)(const struct device *dev, struct usb_device *udev);
};
/**
 * @endcond
 */

/**
 * @brief Reset USB bus
 *
 * Perform USB bus reset, controller may emit UHC_EVT_RESETED
 * at the end of reset signaling.
 *
 * @param[in] dev      Pointer to device struct of the driver instance
 *
 * @return 0 on success, all other values should be treated as error.
 * @retval -EBUSY if the controller is already performing a bus operation
 */
static inline int uhc_bus_reset(const struct device *dev)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	int ret;

	api->lock(dev);
	ret = api->bus_reset(dev);
	api->unlock(dev);

	return ret;
}

/**
 * @brief Enable Start of Frame generator
 *
 * Enable SOF generator.
 *
 * @param[in] dev      Pointer to device struct of the driver instance
 *
 * @return 0 on success, all other values should be treated as error.
 * @retval -EALREADY if already enabled
 */
static inline int uhc_sof_enable(const struct device *dev)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	int ret;

	api->lock(dev);
	ret = api->sof_enable(dev);
	api->unlock(dev);

	return ret;
}

/**
 * @brief Suspend USB bus
 *
 * Disable SOF generator and emit UHC_EVT_SUSPENDED event when USB bus
 * is suspended.
 *
 * @param[in] dev      Pointer to device struct of the driver instance
 *
 * @return 0 on success, all other values should be treated as error.
 * @retval -EALREADY if already suspended
 */
static inline int uhc_bus_suspend(const struct device *dev)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	int ret;

	api->lock(dev);
	ret = api->bus_suspend(dev);
	api->unlock(dev);

	return ret;
}

/**
 * @brief Resume USB bus
 *
 * Signal resume for at least 20ms, emit UHC_EVT_RESUMED at the end of USB
 * bus resume signaling. The SoF generator should subsequently start within 3ms.
 *
 * @param[in] dev      Pointer to device struct of the driver instance
 *
 * @return 0 on success, all other values should be treated as error.
 * @retval -EBUSY if the controller is already performing a bus operation
 */
static inline int uhc_bus_resume(const struct device *dev)
{
	const struct uhc_driver_api *api = DEVICE_API_GET(uhc, dev);
	int ret;

	api->lock(dev);
	ret = api->bus_resume(dev);
	api->unlock(dev);

	return ret;
}

/**
 * @brief Allocate UHC transfer
 *
 * Allocate a new transfer from common transfer pool.
 * Transfer has no buffer after allocation, but can be allocated
 * and added from different pools.
 *
 * @param[in] dev     Pointer to device struct of the driver instance
 * @param[in] ep      Endpoint address
 * @param[in] udev    Pointer to USB device
 * @param[in] cb      Transfer completion callback
 * @param[in] cb_priv Completion callback callback private data
 *
 * @return pointer to allocated transfer or NULL on error.
 */
struct uhc_transfer *uhc_xfer_alloc(const struct device *dev,
				    const uint8_t ep,
				    struct usb_device *const udev,
				    void *const cb,
				    void *const cb_priv);

/**
 * @brief Allocate UHC transfer with buffer
 *
 * Allocate a new transfer from common transfer pool with buffer.
 *
 * @param[in] dev     Pointer to device struct of the driver instance
 * @param[in] ep      Endpoint address
 * @param[in] udev    Pointer to USB device
 * @param[in] cb      Transfer completion callback
 * @param[in] cb_priv Completion callback callback private data
 * @param[in] size    Size of the buffer
 *
 * @return pointer to allocated transfer or NULL on error.
 */
struct uhc_transfer *uhc_xfer_alloc_with_buf(const struct device *dev,
					     const uint8_t ep,
					     struct usb_device *const udev,
					     void *const cb,
					     void *const cb_priv,
					     size_t size);

/**
 * @brief Increment the UHC transfer reference
 *
 * @param[in] xfer A valid pointer on a UHC transfer
 */
void uhc_xfer_ref(struct uhc_transfer *const xfer);

/**
 * @brief Decrement the UHC transfer reference
 *
 * Decrement the reference and release once the last one is dropped.
 * It is safe to be called from any context.
 *
 * @param[in] xfer A valid pointer on a UHC transfer
 *
 * @return true if the transfer was released, false otherwise.
 */
bool uhc_xfer_unref(struct uhc_transfer *const xfer);

/**
 * @brief Free UHC transfer and any buffers
 *
 * Free any buffers and put the transfer back into the transfer pool.
 *
 * @param[in] dev    Pointer to device struct of the driver instance
 * @param[in] xfer   Pointer to UHC transfer
 *
 * @return 0 on success, all other values should be treated as error.
 */
int uhc_xfer_free(const struct device *dev,
		  struct uhc_transfer *const xfer);

/**
 * @brief Add UHC transfer buffer
 *
 * Add a previously allocated buffer to the transfer.
 *
 * @param[in] dev    Pointer to device struct of the driver instance
 * @param[in] xfer   Pointer to UHC transfer
 * @param[in] buf    Pointer to UHC request buffer
 *
 * @return pointer to allocated request or NULL on error.
 */
int uhc_xfer_buf_add(const struct device *dev,
		     struct uhc_transfer *const xfer,
		     struct net_buf *buf);
/**
 * @brief Allocate UHC transfer buffer
 *
 * Allocate a new buffer from common request buffer pool and
 * assign it to the transfer if the xfer parameter is not NULL.
 *
 * @param[in] dev    Pointer to device struct of the driver instance
 * @param[in] size   Size of the request buffer
 *
 * @return pointer to allocated request or NULL on error.
 */
struct net_buf *uhc_xfer_buf_alloc(const struct device *dev,
				   const size_t size);

/**
 * @brief Free UHC request buffer
 *
 * Put the buffer back into the request buffer pool.
 *
 * @param[in] dev    Pointer to device struct of the driver instance
 * @param[in] buf    Pointer to UHC request buffer
 */
void uhc_xfer_buf_free(const struct device *dev, struct net_buf *const buf);

/**
 * @brief Queue USB host controller transfer
 *
 * Add transfer to the queue. If the queue is empty, the transfer
 * can be claimed by the controller immediately.
 *
 * @param[in] dev    Pointer to device struct of the driver instance
 * @param[in] xfer   Pointer to UHC transfer
 *
 * @return 0 on success, all other values should be treated as error.
 * @retval -EPERM controller is not initialized
 */
int uhc_ep_enqueue(const struct device *dev, struct uhc_transfer *const xfer);

/**
 * @brief Remove a USB host controller transfers from queue
 *
 * Not implemented yet.
 *
 * @param[in] dev    Pointer to device struct of the driver instance
 * @param[in] xfer   Pointer to UHC transfer
 *
 * @return 0 on success, all other values should be treated as error.
 * @retval -EPERM controller is not initialized
 */
int uhc_ep_dequeue(const struct device *dev, struct uhc_transfer *const xfer);

/**
 * @brief Initialize USB host controller
 *
 * Initialize USB host controller.
 *
 * @param[in] dev      Pointer to device struct of the driver instance
 * @param[in] event_cb Event callback from the higher layer (USB host stack)
 * @param[in] event_ctx Opaque pointer to higher layer context
 *
 * @return 0 on success, all other values should be treated as error.
 * @retval -EINVAL on parameter error (no callback is passed)
 * @retval -EALREADY already initialized
 */
int uhc_init(const struct device *dev,
	     uhc_event_cb_t event_cb, const void *const event_ctx);

/**
 * @brief Enable USB host controller
 *
 * Enable powered USB host controller and allow host stack to
 * recognize and enumerate devices.
 *
 * @param[in] dev    Pointer to device struct of the driver instance
 *
 * @return 0 on success, all other values should be treated as error.
 * @retval -EPERM controller is not initialized
 * @retval -EALREADY already enabled
 */
int uhc_enable(const struct device *dev);

/**
 * @brief Disable USB host controller
 *
 * Disable enabled USB host controller.
 *
 * @param[in] dev    Pointer to device struct of the driver instance
 *
 * @return 0 on success, all other values should be treated as error.
 * @retval -EALREADY already disabled
 */
int uhc_disable(const struct device *dev);

/**
 * @brief Poweroff USB host controller
 *
 * Shut down the controller completely to reduce energy consumption
 * or to change the role of the controller.
 *
 * @param[in] dev    Pointer to device struct of the driver instance
 *
 * @return 0 on success, all other values should be treated as error.
 * @retval -EALREADY controller is already uninitialized
 */
int uhc_shutdown(const struct device *dev);

/**
 * @brief Commit active endpoint state for @a udev to the host controller
 *
 * Call when the host stack has completed the active USB endpoint state for
 * @a udev (descriptors parsed for the current configuration or alternate
 * setting). The HCD applies that state and returns only when endpoints are
 * ready for new transfers, or returns an error.
 *
 * @param dev  UHC device
 * @param udev USB device with endpoint descriptors populated
 *
 * @return 0 on success or if the driver has no optional hook; negative errno on failure.
 * @retval -EINVAL @a dev or @a udev is NULL
 * @retval -EPERM Controller is not initialized (checked under the controller lock
 *         even when the optional hook is absent)
 * @retval 0 Hook not implemented on an initialized controller (successful no-op)
 * @retval negative errno HCD failure
 */
int uhc_endpoints_commit(const struct device *dev, struct usb_device *udev);
/**
 * @brief Recover an endpoint after a USB-level recovery event
 *
 * @param dev UHC device
 * @param udev USB device
 * @param ep Endpoint address affected by the recovery (0 to apply device-wide
 *	     recovery where the HCD requires it)
 * @param reason Host-visible recovery reason
 *
 * @retval 0 Endpoint ready for a new transfer, or hook not implemented (successful
 *         no-op without taking the controller lock when the hook is NULL)
 * @retval -EINVAL Invalid @a dev or @a udev, or unknown @a reason
 * @retval -EPERM Controller is not initialized (hook present only)
 * @retval -ENODEV Device disconnected (HCD)
 * @retval -ETIMEDOUT Recovery did not complete in bounded time (HCD)
 * @retval negative errno Endpoint cannot be reused safely (HCD)
 *
 * @a ep and @a reason are passed to the HCD unchanged. Endpoint address @c 0 may
 * request device-wide recovery where the HCD requires it.
 */
int uhc_endpoint_recover(const struct device *dev, struct usb_device *udev, uint8_t ep,
			 enum uhc_ep_recovery_reason reason);
/**
 * @brief Root default-state transition after root connect or port reset
 *
 * Serialize host-controller root reset and device preparation under one
 * controller lock so no other UHC operation can interleave between physical
 * port reset and default control-endpoint readiness.
 *
 * Root-tier @a udev only (@c udev->hub == NULL). Does not perform USB Chapter 9
 * enumeration (no GET_DESCRIPTOR, SET_ADDRESS, or SET_CONFIGURATION).
 *
 * When both @c root_port_reset and @c device_prepare are non-NULL, they run
 * in that order under the controller lock. If either split hook is missing
 * but @c bus_reset is implemented, falls back to @a bus_reset only (no partial
 * split). Hub-tier port reset is host Chapter 11 policy, not this API.
 *
 * @param dev UHC device
 * @param udev Root USB device being enumerated
 *
 * @retval 0 Device is ready for DEFAULT-state control transfers
 * @retval -EINVAL Invalid argument or hub-tier @a udev
 * @retval -ENOTSUP No transition implementation on this controller
 * @retval -EPERM Controller is not initialized
 * @retval negative errno HCD failure from reset or preparation
 *
 * When a split @c root_port_reset and @c device_prepare pair runs, an error from
 * either step is returned as-is. The wrapper does not fall back to
 * @c bus_reset after a split step has already started.
 */
int uhc_root_default_state_reset(const struct device *dev, struct usb_device *udev);
/**
 * @brief Optional: allocate HCD resources for @a udev.
 *
 * Controller-private allocation state, including :c:member:`usb_device.slot_id`,
 * is owned by the HCD. The common layer does not track allocation success.
 *
 * @retval 0 Success, or hook not implemented (optional no-op without invoking
 *         the HCD or taking the controller lock)
 * @retval -EINVAL @a dev or @a udev is NULL
 * @retval -EPERM Controller is not initialized (hook present only)
 * @retval negative errno HCD allocation failure
 */
int uhc_device_alloc(const struct device *dev, struct usb_device *udev);
/**
 * @brief Optional: controller-managed USB device addressing.
 *
 * When implemented, the HCD assigns or reports the wire address in
 * @a assigned_addr. When the hook is unset, :c:func:`uhc_device_address`
 * returns @c -ENOTSUP without taking the controller lock. The host stack
 * decides whether to use Chapter 9 SET_ADDRESS; this UHC layer does not
 * perform SET_ADDRESS.
 *
 * @param dev UHC controller device
 * @param udev USB device whose address is assigned
 * @param assigned_addr Output USB address (1–127) on success only
 *
 * @retval 0 Address assigned; @a assigned_addr is valid
 * @retval -EINVAL @a dev, @a udev, or @a assigned_addr is NULL
 * @retval -ENOTSUP Hook not implemented (use CH9 SET_ADDRESS; lock not taken)
 * @retval -EPERM Controller is not initialized (hook present)
 * @retval negative errno HCD failure (no silent CH9 fallback)
 *
 * @note @a assigned_addr is valid only when this function returns @c 0.
 *       On non-zero return, callers must not rely on @a assigned_addr.
 */
int uhc_device_address(const struct device *dev, struct usb_device *udev, uint8_t *assigned_addr);
/**
 * @brief Release HCD resources for @a udev on disconnect.
 *
 * When the optional hook is implemented, the HCD must tolerate repeated calls.
 *
 * @retval 0 Success, hook not implemented, or controller uninitialized (hook
 *         skipped to permit teardown after controller shutdown)
 * @retval -EINVAL @a dev or @a udev is NULL
 * @retval negative errno HCD teardown failure
 */
int uhc_device_free(const struct device *dev, struct usb_device *udev);
/**
 * @brief Get USB host controller capabilities
 *
 * Obtain the capabilities of the controller
 * such as high speed (HS), and more.
 *
 * @param[in] dev    Pointer to device struct of the driver instance
 *
 * @return USB host controller capabilities.
 */
static inline struct uhc_device_caps uhc_caps(const struct device *dev)
{
	struct uhc_data *data = dev->data;

	return data->caps;
}

/**
 * @brief Get pointer to higher layer context
 *
 * The address of the context is passed as an argument to the uhc_init()
 * function and is stored in the uhc data.
 *
 * @param[in] dev Pointer to device struct of the driver instance
 *
 * @return Opaque pointer to higher layer context
 */
static inline const void *uhc_get_event_ctx(const struct device *dev)
{
	struct uhc_data *data = dev->data;

	return data->event_ctx;
}

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_UHC_H */
