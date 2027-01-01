/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/* Interface between the test and its guests, in the last page of the guest RAM */

#ifndef MAILBOX_H_
#define MAILBOX_H_

#include <zephyr/sys/atomic.h>

#define MAILBOX_OFFSET	(MB(2) - KB(4))
#define UNMAPPED_ADDR	0x0b000000U

enum guest_command {
	CMD_NONE,	/* also the value after the hypervisor cleared the RAM */
	CMD_SPIN,	/* spin with interrupts masked */
	CMD_SUSPEND,	/* PSCI CPU_SUSPEND until a timer interrupt */
	CMD_HOTPLUG,	/* power the last CPU off and on again, to call SYSTEM_OFF */
	CMD_FP,		/* check that the FP registers survive exits */
	CMD_IRQ_BURST,	/* take more interrupts than there are list registers */
	CMD_ROUTE_WAKE,	/* route an SPI to a suspended peer vCPU, then reroute back */
	CMD_RTC,	/* take an interrupt from the assigned RTC */
	CMD_SHARED,	/* increment the first word of the shared memory */
	CMD_SHARED_EXEC,/* attempt to execute code from shared memory (must fault via XN) */
	CMD_RESET,	/* PSCI SYSTEM_RESET */
	CMD_OFF,	/* PSCI SYSTEM_OFF */
	CMD_FAULT,	/* access UNMAPPED_ADDR */
};

enum guest_result {
	RESULT_PASS = 1,
	RESULT_FAIL,
};

struct guest_mailbox {
	atomic_t command;
	atomic_t result;
	atomic_t ticks[2];	/* incremented by a periodic thread on each CPU */
};

#endif /* MAILBOX_H_ */
