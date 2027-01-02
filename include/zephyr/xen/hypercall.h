/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2021-2025 EPAM Systems
 */

/**
 * @file
 * @brief Low-level Xen hypercall declarations.
 * @ingroup xen_hypercalls
 */

#ifndef ZEPHYR_INCLUDE_XEN_HYPERCALL_H_
#define ZEPHYR_INCLUDE_XEN_HYPERCALL_H_

#include <zephyr/xen/dmop.h>

/**
 * @defgroup xen_hypercalls Xen hypercalls
 * @ingroup xen_internal
 * @brief Invoke Xen hypercalls using architecture-specific entry points.
 * @{
 */

/**
 * @brief Read from or write to the Xen console.
 *
 * @param op CONSOLEIO_read or CONSOLEIO_write.
 * @param cnt Maximum number of bytes to read or number of bytes to write.
 * @param str Destination buffer for reads or source buffer for writes.
 *
 * @return Number of bytes read, zero on successful write, or a negative Xen error code.
 */
int HYPERVISOR_console_io(int op, int cnt, char *str);

/**
 * @brief Perform a vCPU scheduling operation.
 *
 * @param op Xen SCHEDOP_* command.
 * @param param Operation arguments, or NULL for operations such as SCHEDOP_yield.
 *
 * @return Operation-specific result on success, negative Xen error code on failure.
 */
int HYPERVISOR_sched_op(int op, void *param);

/**
 * @brief Manage Xen event channels.
 *
 * @param op Xen EVTCHNOP_* command.
 * @param param Event channel request for the selected operation.
 *
 * @return Operation-specific result on success, negative Xen error code on failure.
 */
int HYPERVISOR_event_channel_op(int op, void *param);

/**
 * @brief Perform a hardware virtual machine (HVM) operation.
 *
 * @param op Xen HVMOP_* command.
 * @param param HVM request for the selected operation.
 *
 * @return Operation-specific result on success, negative Xen error code on failure.
 */
int HYPERVISOR_hvm_op(int op, void *param);

/**
 * @brief Query or modify guest memory.
 *
 * @param op Xen XENMEM_* command.
 * @param param Memory request, or NULL if the operation takes no argument.
 *
 * @return Operation-specific result on success, negative Xen error code on failure.
 */
int HYPERVISOR_memory_op(int op, void *param);

/**
 * @brief Submit a batch of grant table operations.
 *
 * @param op Xen GNTTABOP_* command.
 * @param uop Array of requests for the selected command.
 * @param count Number of requests in @p uop.
 *
 * @return Hypercall result. Check individual request status fields where provided.
 */
int HYPERVISOR_grant_table_op(int op, void *uop, unsigned int count);

/**
 * @brief Issue a device model request for a domain.
 *
 * @param domid Target domain identifier.
 * @param nr_bufs Number of buffer descriptors in @p bufs.
 * @param bufs Buffer descriptors, the first of which identifies the request.
 *
 * @return Operation-specific result on success, negative Xen error code on failure.
 */
int HYPERVISOR_dm_op(domid_t domid, unsigned int nr_bufs, struct xen_dm_op_buf *bufs);

/**
 * @brief Query Xen version information or capabilities.
 *
 * @param op Xen XENVER_* command.
 * @param param Query buffer, or NULL for queries such as XENVER_version.
 *
 * @return Operation-specific result on success, negative Xen error code on failure.
 */
int HYPERVISOR_xen_version(int op, void *param);

/**
 * @brief Query or control a virtual CPU.
 *
 * @param op Xen VCPUOP_* command.
 * @param vcpuid Index of the target vCPU.
 * @param param Operation arguments, or NULL if none are required.
 *
 * @return Operation-specific result on success, negative Xen error code on failure.
 */
int HYPERVISOR_vcpu_op(int op, unsigned int vcpuid, void *param);

/**
 * @brief Invoke the Xen Security Modules (XSM) interface.
 *
 * @param param Request for the active security module.
 *
 * @return Operation-specific result on success, negative Xen error code on failure.
 */
int HYPERVISOR_xsm_op(void *param);

#ifdef CONFIG_XEN_DOM0
/**
 * @brief Perform a domain control operation.
 *
 * @param param Xen domctl request specifying the command and target domain.
 *
 * @return Operation-specific result on success, negative Xen error code on failure.
 */
int HYPERVISOR_domctl(void *param);

/**
 * @brief Perform a system-wide Xen control operation.
 *
 * @param param Xen sysctl request specifying the command and its arguments.
 *
 * @return Operation-specific result on success, negative Xen error code on failure.
 */
int HYPERVISOR_sysctl(void *param);
#endif

/** @} */

#endif /* ZEPHYR_INCLUDE_XEN_HYPERCALL_H_ */
