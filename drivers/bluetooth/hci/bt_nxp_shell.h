/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: Copyright 2026 NXP */
#ifndef DRIVERS_BLUETOOTH_HCI_BT_NXP_SHELL_H_
#define DRIVERS_BLUETOOTH_HCI_BT_NXP_SHELL_H_

#include <stdint.h>
#include <zephyr/sys/util.h>

/* Driver-private notifications. Never called from the UART ISR. */
#if defined(CONFIG_BT_NXP_SHELL_INTERFACE)
uint32_t bt_nxp_shell_ir_ack(void);
void bt_nxp_shell_recovery_begin(uint32_t generation);
void bt_nxp_shell_recovery_open(uint32_t generation);
void bt_nxp_shell_recovery_retry(uint32_t generation);
void bt_nxp_shell_recovery_cancel(uint32_t generation);
#else
static inline uint32_t bt_nxp_shell_ir_ack(void)
{
	return 0;
}

static inline void bt_nxp_shell_recovery_begin(uint32_t generation)
{
	ARG_UNUSED(generation);
}

static inline void bt_nxp_shell_recovery_open(uint32_t generation)
{
	ARG_UNUSED(generation);
}

static inline void bt_nxp_shell_recovery_retry(uint32_t generation)
{
	ARG_UNUSED(generation);
}

static inline void bt_nxp_shell_recovery_cancel(uint32_t generation)
{
	ARG_UNUSED(generation);
}
#endif

#endif /* DRIVERS_BLUETOOTH_HCI_BT_NXP_SHELL_H_ */
