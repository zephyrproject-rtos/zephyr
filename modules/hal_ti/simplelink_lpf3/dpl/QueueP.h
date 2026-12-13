/*
 * Copyright (c) 2024, Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 *  ======== QueueP.h ========
 */

#ifndef ZEPHYR_MODULES_HAL_TI_SIMPLELINK_LPF3_DPL_QUEUEP_H_
#define ZEPHYR_MODULES_HAL_TI_SIMPLELINK_LPF3_DPL_QUEUEP_H_

#include <stdbool.h>
#include <stdint.h>

typedef struct _QueueP_Elem {
	struct _QueueP_Elem *volatile next;
	struct _QueueP_Elem *volatile prev;
} QueueP_Elem;

typedef struct _QueueP_Obj {
	QueueP_Elem elem;
} QueueP_Obj;

typedef struct _QueueP_Obj *QueueP_Handle;

void QueueP_init(QueueP_Obj *obj);
uintptr_t QueueP_head(QueueP_Obj *obj);
uintptr_t QueueP_next(QueueP_Elem *qelem);
uintptr_t QueueP_prev(QueueP_Elem *qelem);
uintptr_t QueueP_get(QueueP_Obj *obj);
void QueueP_put(QueueP_Obj *obj, QueueP_Elem *elem);
void QueueP_remove(QueueP_Elem *qelem);
bool QueueP_empty(QueueP_Obj *obj);

#endif /* ZEPHYR_MODULES_HAL_TI_SIMPLELINK_LPF3_DPL_QUEUEP_H_ */
