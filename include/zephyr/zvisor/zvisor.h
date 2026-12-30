/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup zvisor
 * @brief ZVisor static partitioning hypervisor API
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_ZVISOR_H_
#define ZEPHYR_INCLUDE_ZVISOR_ZVISOR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/clock.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Static partitioning hypervisor
 * @defgroup zvisor ZVisor
 * @since 4.6
 * @version 0.1.0
 * @ingroup os_services
 * @{
 */

/** Virtual machine, defined by a @c zephyr,zvisor-vm devicetree node */
struct zvisor_vm;

/** Virtual machine lifecycle state */
enum zvisor_vm_state {
	/** Known from the devicetree, without virtual CPU threads */
	ZVISOR_VM_STATE_DEFINED = 0,
	/** The image is loaded and the guest has not run yet */
	ZVISOR_VM_STATE_READY,
	/** At least one virtual CPU is running, starting, or completing a guest reset */
	ZVISOR_VM_STATE_RUNNING,
	/** The virtual machine is not running and its image will be loaded on the next start */
	ZVISOR_VM_STATE_STOPPED,
	/** Stopped by the hypervisor after a fault, retrieved with zvisor_vm_fault_wait() */
	ZVISOR_VM_STATE_FAULTED,
};

/** Reason of a fault */
enum zvisor_fault_reason {
	/** Access to an address without memory or device */
	ZVISOR_FAULT_ADDRESS,
	/** Exception that the hypervisor does not handle */
	ZVISOR_FAULT_TRAP,
	/** Contained asynchronous error of the memory system */
	ZVISOR_FAULT_SERROR,
	/** The image could not be loaded again during an asynchronous guest reset */
	ZVISOR_FAULT_RELOAD,
};

/** Static immutable metadata of a virtual machine */
struct zvisor_vm_info {
	/** Identifier, the @c reg value of the devicetree node */
	uint32_t id;
	/** Number of virtual CPUs */
	uint32_t vcpu_count;
	/** Static NUL-terminated name of the virtual machine */
	const char *name;
};

/** Architecture-agnostic description of a virtual machine fault */
struct zvisor_vm_fault {
	/** Reason */
	enum zvisor_fault_reason reason;
	/** Virtual CPU reg in the guest (0 for @ref ZVISOR_FAULT_RELOAD) */
	uint32_t vcpu;
	/** Physical CPU reg in the host (0 for @ref ZVISOR_FAULT_RELOAD) */
	uint64_t pcpu;
	/** Program counter (0 for @ref ZVISOR_FAULT_RELOAD) */
	uint64_t pc;
	/** Faulting guest physical address of a @ref ZVISOR_FAULT_ADDRESS (0 otherwise) */
	uint64_t addr;
};

/**
 * @brief Callback of zvisor_vm_foreach()
 *
 * @param vm Virtual machine
 * @param user_data Argument of zvisor_vm_foreach()
 *
 * @return 0 to continue, or another value to stop
 */
typedef int (*zvisor_vm_foreach_cb_t)(const struct zvisor_vm *vm, void *user_data);

/**
 * @brief Chunk reader callback for loading a guest binary image
 *
 * Read @p len bytes starting at byte offset @p offset of the guest image into
 * @p buf. This allows loading guests from flash partitions, filesystems, or
 * external memory without linking the guest binary into the hypervisor image.
 * During an asynchronous guest @c SYSTEM_RESET, this callback is invoked from
 * the last vCPU thread that goes offline (which may differ from the vCPU that
 * issued the reset), so it must be thread-safe and fit within
 * @kconfig{CONFIG_ZVISOR_VCPU_STACK_SIZE}.
 *
 * @param offset Byte offset from the start of the guest image
 * @param buf Destination buffer in host memory
 * @param len Number of bytes to read
 * @param user_data Opaque argument from @ref zvisor_image::user_data
 *
 * @retval 0 Success
 * @retval -errno Negative errno code on read failure
 */
typedef int (*zvisor_image_read_t)(size_t offset, void *buf, size_t len, void *user_data);

/** Guest binary image source */
struct zvisor_image {
	/** Size of the guest binary image in bytes */
	size_t size;
	/** Chunk reader callback, or NULL when only preloaded cold start is used */
	zvisor_image_read_t read;
	/** Opaque argument passed to @ref read */
	void *user_data;
	/**
	 * True when a bootloader already placed the image at the VM boot
	 * physical address. Consumed on the first start; subsequent resets or
	 * guest SYSTEM_RESET require @ref read or another call to
	 * zvisor_vm_image_set().
	 */
	bool preloaded;
};

/**
 * @brief Initialize ZVisor
 *
 * Validate per-CPU virtualization capabilities, map the physical CPUs of every
 * virtual machine, build guest address spaces and connect assigned device
 * interrupts. Call this once from the host application after all CPUs used by
 * virtual machines are online.
 *
 * @retval 0 Success
 * @retval -EALREADY Already initialized
 * @retval -EINPROGRESS Initialization is currently running on another thread
 * @retval -EFBIG An embedded image does not fit in its guest boot memory
 * @retval -EINVAL A virtual machine has an unavailable CPU, out-of-range host
 *                 physical address, or zero-size embedded image
 * @retval -ENOMEM Insufficient translation tables for a guest address space
 * @retval -ENOTSUP A physical CPU lacks required virtualization capabilities
 */
int zvisor_init(void);

/**
 * @brief Get the CPUs that do not belong to a virtual machine
 *
 * Host threads that must not wait for a guest have to run on these CPUs.
 * Returns 0 before zvisor_init() succeeds, or when every CPU is assigned to a
 * virtual machine. Covers logical CPU numbers 0 through 31.
 *
 * @return Bitmask of logical CPU numbers (0..31)
 */
uint32_t zvisor_host_cpu_mask_get(void);

/**
 * @brief Get a virtual machine by its identifier
 *
 * @param id @c reg value of the devicetree node
 *
 * @return Virtual machine, or NULL if there is none or zvisor_init() has not succeeded
 */
const struct zvisor_vm *zvisor_vm_get_by_id(uint32_t id);

/**
 * @brief Call a function for each virtual machine
 *
 * @param cb Function to call (must not be NULL). Return a positive value to
 *           stop iteration cleanly without colliding with negative errno codes.
 * @param user_data Argument for @p cb, may be NULL
 *
 * @retval -EINPROGRESS zvisor_init() has not completed
 * @return Non-zero value of @p cb that stopped the iteration, 0, or the
 *         negative errno value from a failed zvisor_init()
 */
int zvisor_vm_foreach(zvisor_vm_foreach_cb_t cb, void *user_data);

/**
 * @brief Set or replace the guest binary image source of a virtual machine
 *
 * Bind an external or updated guest image to @p vm without rebuilding the
 * hypervisor. May be called whenever @p vm is not running. Only the descriptor
 * is copied; @ref zvisor_image::read and @ref zvisor_image::user_data are
 * invoked on subsequent loads and must remain valid while the binding is active
 * (including across zvisor_vm_destroy()). If @p vm is in
 * @ref ZVISOR_VM_STATE_READY, it moves to @ref ZVISOR_VM_STATE_STOPPED so the
 * next zvisor_vm_start() loads the new image. In @ref ZVISOR_VM_STATE_FAULTED,
 * the image binding is updated while @p vm remains faulted until recovered with
 * zvisor_vm_reset().
 *
 * @param vm Virtual machine (must not be NULL)
 * @param image Image source descriptor
 *
 * @retval 0 Success
 * @retval -EBUSY @p vm is running or another lifecycle operation is in progress
 * @retval -EFBIG Image size exceeds the guest boot RAM size
 * @retval -EINVAL @p image is NULL, @ref zvisor_image::size is zero, or neither
 *                 @ref zvisor_image::read nor @ref zvisor_image::preloaded is set
 */
int zvisor_vm_image_set(const struct zvisor_vm *vm, const struct zvisor_image *image);

/**
 * @brief Get static metadata of a virtual machine
 *
 * Reads immutable devicetree properties without locking.
 *
 * @param vm Virtual machine (must not be NULL)
 * @param[out] info Destination for static metadata (must not be NULL)
 */
void zvisor_vm_info_get(const struct zvisor_vm *vm, struct zvisor_vm_info *info);

/**
 * @brief Get the current lifecycle state of a virtual machine
 *
 * The returned state is a point-in-time snapshot; concurrent transitions may
 * occur after return.
 *
 * @param vm Virtual machine (must not be NULL)
 *
 * @return Current lifecycle state
 */
enum zvisor_vm_state zvisor_vm_state_get(const struct zvisor_vm *vm);

/**
 * @brief Create a virtual machine
 *
 * Load the image and create the virtual CPU threads.
 *
 * @param vm Virtual machine (must not be NULL)
 *
 * @retval 0 The virtual machine is in @ref ZVISOR_VM_STATE_READY
 * @retval -EALREADY The virtual machine is not in @ref ZVISOR_VM_STATE_DEFINED
 * @retval -EBUSY Another lifecycle operation is in progress on @p vm
 * @retval -EINVAL A virtual CPU thread could not be pinned to its physical CPU
 * @retval -ENOENT No embedded or external image is bound to @p vm, or a
 *                 preloaded image without @ref zvisor_image::read was already
 *                 consumed by a prior start
 * @retval -ENOMEM The guest RAM cannot be mapped for loading
 * @retval -ENOTSUP Data cache maintenance is not supported
 * @retval -errno Negative errno returned by @ref zvisor_image::read
 */
int zvisor_vm_create(const struct zvisor_vm *vm);

/**
 * @brief Start a virtual machine
 *
 * Run the boot CPU from the start of the guest RAM. A virtual machine in
 * @ref ZVISOR_VM_STATE_STOPPED has its image reloaded first; if reloading fails,
 * @p vm remains in @ref ZVISOR_VM_STATE_STOPPED and the error is returned.
 *
 * @param vm Virtual machine (must not be NULL)
 *
 * @retval 0 The virtual machine is in @ref ZVISOR_VM_STATE_RUNNING
 * @retval -EALREADY The virtual machine is already running
 * @retval -EBUSY Another lifecycle operation is in progress on @p vm
 * @retval -EIO The virtual machine is in @ref ZVISOR_VM_STATE_FAULTED
 * @retval -ENOENT No embedded or external image is bound to @p vm, or a
 *                 preloaded image without @ref zvisor_image::read was already
 *                 consumed by a prior start
 * @retval -ENOMEM The guest RAM cannot be mapped for loading
 * @retval -ENOTSUP Data cache maintenance is not supported
 * @retval -EPERM The virtual machine is in @ref ZVISOR_VM_STATE_DEFINED
 * @retval -errno Negative errno returned by @ref zvisor_image::read
 */
int zvisor_vm_start(const struct zvisor_vm *vm);

/**
 * @brief Stop a virtual machine
 *
 * All virtual CPUs are forced out of the guest, which is not notified. A
 * running virtual machine moves to @ref ZVISOR_VM_STATE_STOPPED. The call has no
 * effect in @ref ZVISOR_VM_STATE_DEFINED, @ref ZVISOR_VM_STATE_READY or
 * @ref ZVISOR_VM_STATE_STOPPED. On @c -ETIMEDOUT, the stop request remains active
 * and running resources are preserved; the caller may invoke zvisor_vm_stop() again.
 *
 * @param vm Virtual machine (must not be NULL)
 *
 * @retval 0 No virtual CPU is on
 * @retval -EBUSY Another lifecycle operation is in progress on @p vm
 * @retval -EIO The virtual machine is in @ref ZVISOR_VM_STATE_FAULTED
 * @retval -ETIMEDOUT The virtual machine is still stopping after
 *                    @kconfig{CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS}
 */
int zvisor_vm_stop(const struct zvisor_vm *vm);

/**
 * @brief Reset a virtual machine
 *
 * Stop the virtual machine if it runs, and load its image again. This is also
 * the way to recover from a fault. If reloading fails, @p vm moves to
 * @ref ZVISOR_VM_STATE_STOPPED so a partially loaded image cannot be started.
 *
 * @param vm Virtual machine (must not be NULL)
 *
 * @retval 0 The virtual machine is in @ref ZVISOR_VM_STATE_READY
 * @retval -EBUSY Another lifecycle operation is in progress on @p vm
 * @retval -ENOENT No embedded or external image is bound to @p vm, or a
 *                 preloaded image without @ref zvisor_image::read was already
 *                 consumed by a prior start
 * @retval -ENOMEM The guest RAM cannot be mapped for loading
 * @retval -ENOTSUP Data cache maintenance is not supported
 * @retval -EPERM The virtual machine is in @ref ZVISOR_VM_STATE_DEFINED
 * @retval -ETIMEDOUT The virtual machine is still stopping after
 *                    @kconfig{CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS}
 * @retval -errno Negative errno returned by @ref zvisor_image::read
 */
int zvisor_vm_reset(const struct zvisor_vm *vm);

/**
 * @brief Destroy a virtual machine
 *
 * Stop the virtual machine if it runs, and terminate its virtual CPU threads.
 * Any external image source bound via zvisor_vm_image_set() is preserved.
 *
 * @param vm Virtual machine (must not be NULL)
 *
 * @retval 0 The virtual machine is in @ref ZVISOR_VM_STATE_DEFINED
 * @retval -EBUSY Another lifecycle operation is in progress on @p vm
 * @retval -ETIMEDOUT The virtual machine is still stopping after
 *                    @kconfig{CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS}
 */
int zvisor_vm_destroy(const struct zvisor_vm *vm);

/**
 * @brief Wait until a virtual machine is faulted and copy its fault record
 *
 * Atomically verifies that @p vm is currently in @ref ZVISOR_VM_STATE_FAULTED
 * and copies the recorded fault into @p fault when non-NULL. This observes the
 * live state rather than queuing past events: if another thread concurrently
 * resets or destroys and recreates @p vm before wake-up, waiting continues
 * until @p timeout expires. Pass @c K_NO_WAIT to query without blocking.
 * Leaves @p fault unmodified unless 0 is returned.
 *
 * @param vm Virtual machine (must not be NULL)
 * @param[out] fault Optional destination for the fault record, may be NULL
 * @param timeout Time to wait
 *
 * @retval 0 The virtual machine is in @ref ZVISOR_VM_STATE_FAULTED
 * @retval -EAGAIN The timeout expired before a fault occurred
 * @retval -ECANCELED The virtual machine is in @ref ZVISOR_VM_STATE_DEFINED
 */
int zvisor_vm_fault_wait(const struct zvisor_vm *vm, struct zvisor_vm_fault *fault,
			 k_timeout_t timeout);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_ZVISOR_H_ */
