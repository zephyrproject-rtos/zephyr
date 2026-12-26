/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Command Completion Event correlation (xHCI §6.4.2.2 Command TRB Pointer).
 */

#ifndef ZEPHYR_USB_XHCI_CMD_MATCH_H
#define ZEPHYR_USB_XHCI_CMD_MATCH_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Whether a Command Completion Event matches the waiting command.
 *
 * @param wait_trb_phys Physical address of the command TRB being waited on
 *                      (0 means no waiter)
 * @param evt_cmd_ptr   Command TRB Pointer from the completion event
 *
 * @retval true  Event may wake the waiter
 * @retval false Stale / mismatched / no waiter — reject
 */
static inline bool xhci_cmd_completion_matches(uint64_t wait_trb_phys, uint64_t evt_cmd_ptr)
{
	if (wait_trb_phys == 0ULL) {
		return false;
	}

	return evt_cmd_ptr == wait_trb_phys;
}

#endif /* ZEPHYR_USB_XHCI_CMD_MATCH_H */
