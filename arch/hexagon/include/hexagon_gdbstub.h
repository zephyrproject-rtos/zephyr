/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_GDBSTUB_H_
#define ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_GDBSTUB_H_

#include <stdbool.h>

struct event_context;

/* Enter the stub on a trap0 event. Returns false if it is not for the stub. */
bool z_hexagon_gdb_trap(struct event_context *ctx);

/* Enter the stub on a fault. Returns false to take the fatal error path. */
bool z_hexagon_gdb_fault(unsigned int event_num, struct event_context *ctx);

/* Stop in the stub on a fatal error, with reason in r0 */
void z_hexagon_gdb_abort(unsigned int reason);

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_GDBSTUB_H_ */
