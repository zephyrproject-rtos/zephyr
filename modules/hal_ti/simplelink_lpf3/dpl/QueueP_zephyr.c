/*
 * Copyright (c) 2024, Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 *  ======== QueueP_zephyr.c ========
 */

#include <ti/drivers/dpl/HwiP.h>
#include "QueueP.h"

/*
 *  ======== QueueP_init ========
 */
void QueueP_init(QueueP_Obj *obj)
{
	obj->elem.next = obj->elem.prev = &(obj->elem);
}

/*
 *  ======== QueueP_empty ========
 */
bool QueueP_empty(QueueP_Obj *obj)
{
	return (obj->elem.next == &(obj->elem));
}

/*
 *  ======== QueueP_get ========
 */
uintptr_t QueueP_get(QueueP_Obj *obj)
{
	QueueP_Elem *elem;
	uintptr_t key;

	key = HwiP_disable();

	elem = obj->elem.next;

	obj->elem.next = elem->next;
	elem->next->prev = &(obj->elem);

	HwiP_restore(key);

	return (uintptr_t)elem;
}

/*
 *  ======== QueueP_getTail ========
 */
uintptr_t QueueP_getTail(QueueP_Obj *obj)
{
	QueueP_Elem *elem;
	uintptr_t key;

	key = HwiP_disable();

	elem = obj->elem.prev;

	obj->elem.prev = elem->prev;
	elem->prev->next = &(obj->elem);

	HwiP_restore(key);

	return (uintptr_t)elem;
}

/*
 *  ======== QueueP_head ========
 */
uintptr_t QueueP_head(QueueP_Obj *obj)
{
	return (uintptr_t)obj->elem.next;
}

/*
 *  ======== elemClear ========
 */
void QueueP_elemClear(QueueP_Elem *qelem)
{
	qelem->next = qelem->prev = qelem;
}

/*
 *  ======== insert ========
 */
void QueueP_insert(QueueP_Elem *qelem, QueueP_Elem *elem)
{
	QueueP_put((QueueP_Obj *)qelem, elem);
}

/*
 *  ======== next ========
 */
uintptr_t QueueP_next(QueueP_Elem *qelem)
{
	return (uintptr_t)qelem->next;
}

/*
 *  ======== QueueP_prev ========
 */
uintptr_t QueueP_prev(QueueP_Elem *qelem)
{
	return (uintptr_t)qelem->prev;
}

/*
 *  ======== QueueP_put ========
 */
void QueueP_put(QueueP_Obj *obj, QueueP_Elem *elem)
{
	uintptr_t key;

	key = HwiP_disable();

	elem->next = &(obj->elem);
	elem->prev = obj->elem.prev;
	obj->elem.prev->next = elem;
	obj->elem.prev = elem;

	HwiP_restore(key);
}

/*
 *  ======== QueueP_putHead ========
 */
void QueueP_putHead(QueueP_Obj *obj, QueueP_Elem *elem)
{
	uintptr_t key;

	key = HwiP_disable();

	elem->prev = &(obj->elem);
	elem->next = obj->elem.next;
	obj->elem.next->prev = elem;
	obj->elem.next = elem;

	HwiP_restore(key);
}

/*
 *  ======== QueueP_remove ========
 */
void QueueP_remove(QueueP_Elem *qelem)
{
#if defined(__IAR_SYSTEMS_ICC__)
	QueueP_Elem *temp;

	temp = qelem->next;
	qelem->prev->next = temp;
	temp = qelem->prev;
	qelem->next->prev = temp;
#else
	qelem->prev->next = qelem->next;
	qelem->next->prev = qelem->prev;
#endif
}

/*
 *  ======== isQueued ========
 */
bool QueueP_isQueued(QueueP_Elem *qelem)
{
	if ((qelem->prev == qelem) && (qelem->next == qelem)) {
		return false;
	} else {
		return true;
	}
}
