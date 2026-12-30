/*
 * Copyright (c) 2026, Friedt Professional Engineering Services, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief System process numbering APIs
 */

#ifndef ZEPHYR_INCLUDE_SYS_PROCESS_H_
#define ZEPHYR_INCLUDE_SYS_PROCESS_H_

#include <zephyr/kernel.h>
#include <zephyr/sys/thread.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(CONFIG_SYS_PROCESS) || defined(__DOXYGEN__)

/**
 * @brief System-layer process, process-group, and session numbering
 * @defgroup sys_process_apis System process numbering APIs
 *
 * The kernel identifies processes, process groups, and sessions purely by
 * handle; integer identities imply a namespace, and namespaces are an
 * allocation-domain concern, so the number tables live here. Numbers are
 * assigned lowest-free at creation (the reserved idle, init, and kthread
 * processes receive 0, 1, and 2 by boot order) and retired with their object.
 * A group or session is identified by its leader process's handle and
 * numbered after it: its number is the leader's process ID, kept for as long
 * as the group or session exists.
 *
 * @ingroup os_services
 * @{
 */

/**
 * @brief Obtain the numeric ID of a process
 *
 * @param pid process handle (or the handle of any live member thread)
 * @return the numeric process ID, or -ESRCH if @a pid names no process
 */
__syscall int sys_process_id(k_pid_t pid);

/**
 * @brief Look up a process handle by numeric ID
 *
 * @param id numeric process ID
 * @return the process handle, or NULL if no such process exists
 */
__syscall k_pid_t sys_process_find(int id);

/**
 * @brief Obtain the numeric ID of a process group
 *
 * @param pgid leader handle of the process group (as k_getpgid() returns it)
 * @return the numeric group ID, or -ESRCH if @a pgid leads no group
 */
__syscall int sys_pgrp_id(k_pid_t pgid);

/**
 * @brief Look up a process group by numeric ID
 *
 * @param id numeric process group ID
 * @return the group leader's handle, or NULL if no such group exists
 */
__syscall k_pid_t sys_pgrp_find(int id);

/**
 * @brief Obtain the numeric ID of a session
 *
 * @param sid leader handle of the session (as k_getsid() returns it)
 * @return the numeric session ID, or -ESRCH if @a sid leads no session
 */
__syscall int sys_session_id(k_pid_t sid);

/**
 * @brief Look up a session by numeric ID
 *
 * @param id numeric session ID
 * @return the session leader's handle, or NULL if no such session exists
 */
__syscall k_pid_t sys_session_find(int id);

/**
 * @brief Create a new session with the calling process as leader
 *
 * Pool-backed k_session_init(): the session and group cells come from the
 * system pool and return to it when the last member leaves.
 *
 * @return the new session's leader (the calling process), or NULL if the
 *         calling process is already a process-group leader or no cells are
 *         available
 */
__syscall k_pid_t sys_setsid(void);

/**
 * @brief Set the process group of a process
 *
 * Like k_setpgid(), but @a pgid may be NULL: the process then becomes the
 * sole member and leader of a new process group in its session, backed by a
 * cell from the system pool (pool-backed k_process_group_init()).
 *
 * @retval 0 on success
 * @retval -ESRCH if @a pid names no process
 * @retval -EPERM if the target is a session leader
 * @retval -EINVAL if @a pgid leads no live group in the target's session
 * @retval -EAGAIN if @a pgid is NULL and no cell is available
 */
__syscall int sys_setpgid(k_pid_t pid, k_pid_t pgid);

/**
 * @brief Create a child process that resumes at the call site (fork)
 *
 * Equivalent to sys_clone() with SYS_CLONE_VM_COPY and no entry point: the
 * child is a copy of the calling process resuming from this call, which
 * returns twice - the child handle to the parent, NULL to the child.
 *
 * @param child parent-side storage for the child's handle
 *
 * @retval 0 on success, in both the parent and the child
 * @retval -ENOSYS until the address-space duplication substrate is available
 * @retval -EAGAIN if no process record is available
 */
__syscall int sys_fork(k_pid_t *child);

/**
 * @}
 */

#include <zephyr/syscalls/process.h>

#endif /* defined(CONFIG_SYS_PROCESS) || defined(__DOXYGEN__) */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SYS_PROCESS_H_ */
