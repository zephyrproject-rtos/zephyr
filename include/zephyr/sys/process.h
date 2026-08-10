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
 * @}
 */

#include <zephyr/syscalls/process.h>

#endif /* defined(CONFIG_SYS_PROCESS) || defined(__DOXYGEN__) */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SYS_PROCESS_H_ */
