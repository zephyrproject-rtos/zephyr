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

#endif /* ZEPHYR_ARCH_HEXAGON_INCLUDE_HEXAGON_GDBSTUB_H_ */
