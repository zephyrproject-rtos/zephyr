/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief TI MSPM0 generic event fabric routing
 *
 * A publisher peripheral sends an event on a generic route channel selected by its
 * FPUB_x register. A subscriber peripheral receives it by writing the same channel
 * number to its FSUB_x register. The fabric itself has no registers, so routing is
 * entirely a matter of programming the two ends consistently.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_MISC_MSPM0_EVENT_MSPM0_EVENT_H_
#define ZEPHYR_INCLUDE_DRIVERS_MISC_MSPM0_EVENT_MSPM0_EVENT_H_

#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/misc/ti_mspm0_event.h>
#include <zephyr/arch/cpu.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief MSPM0 event fabric routing
 * @defgroup mspm0_event MSPM0 event fabric
 * @ingroup misc_interfaces
 * @{
 */

/** Channel value of a disconnected port */
#define MSPM0_EVENT_CHAN_NONE 0U

/**
 * @brief Channel of publisher port @p idx of a node, MSPM0_EVENT_CHAN_NONE if not set
 *
 * @param node_id Node identifier of the peripheral.
 * @param idx Index into ti,event-pub.
 */
#define MSPM0_EVENT_DT_PUB(node_id, idx)                                                           \
	COND_CODE_1(DT_PROP_HAS_IDX(node_id, ti_event_pub, idx),                                   \
		    (DT_PROP_BY_IDX(node_id, ti_event_pub, idx)), (MSPM0_EVENT_CHAN_NONE))

/** @brief Channel of subscriber port @p idx of a node, MSPM0_EVENT_CHAN_NONE if not set */
#define MSPM0_EVENT_DT_SUB(node_id, idx)                                                           \
	COND_CODE_1(DT_PROP_HAS_IDX(node_id, ti_event_sub, idx),                                   \
		    (DT_PROP_BY_IDX(node_id, ti_event_sub, idx)), (MSPM0_EVENT_CHAN_NONE))

/** @brief GEN_EVENT IMASK bits published on publisher port @p idx of a node, 0 if not set */
#define MSPM0_EVENT_DT_PUB_EVENTS(node_id, idx)                                                    \
	COND_CODE_1(DT_PROP_HAS_IDX(node_id, ti_event_pub_events, idx),                            \
		    (DT_PROP_BY_IDX(node_id, ti_event_pub_events, idx)), (0))

/** @brief Instance variants of MSPM0_EVENT_DT_PUB(), _SUB() and _PUB_EVENTS() */
#define MSPM0_EVENT_DT_INST_PUB(inst, idx)        MSPM0_EVENT_DT_PUB(DT_DRV_INST(inst), idx)
#define MSPM0_EVENT_DT_INST_SUB(inst, idx)        MSPM0_EVENT_DT_SUB(DT_DRV_INST(inst), idx)
#define MSPM0_EVENT_DT_INST_PUB_EVENTS(inst, idx) MSPM0_EVENT_DT_PUB_EVENTS(DT_DRV_INST(inst), idx)

/** Number of generic route channels, numbered 1 to this value */
#define MSPM0_EVENT_NUM_CHANNELS 15

#define Z_MSPM0_EVENT_COUNT_ELEM(node_id, prop, idx, chan)                                         \
	(DT_PROP_BY_IDX(node_id, prop, idx) == (chan))

#define Z_MSPM0_EVENT_COUNT_NODE(node_id, prop, chan)                                              \
	COND_CODE_1(DT_NODE_HAS_PROP(node_id, prop),                                               \
		    ((DT_FOREACH_PROP_ELEM_SEP_VARGS(node_id, prop, Z_MSPM0_EVENT_COUNT_ELEM,      \
						     (+), chan))),                                 \
		    (0))

#define Z_MSPM0_EVENT_COUNT_NODE_SUM(node_id, prop, chan)                                          \
	Z_MSPM0_EVENT_COUNT_NODE(node_id, prop, chan) +

#define Z_MSPM0_EVENT_COUNT(prop, chan)                                                            \
	(DT_FOREACH_STATUS_OKAY_NODE_VARGS(Z_MSPM0_EVENT_COUNT_NODE_SUM, prop, chan) 0)

/* LISTIFY indexes from 0 and channel 0 means disconnected, so check channel idx + 1 */
#define Z_MSPM0_EVENT_CHECK_CHAN(idx, _)                                                           \
	BUILD_ASSERT(Z_MSPM0_EVENT_COUNT(ti_event_pub, (idx) + 1) <= 1,                            \
		     "an event channel has more than one publisher");                              \
	BUILD_ASSERT(Z_MSPM0_EVENT_COUNT(ti_event_sub, (idx) + 1) <= 2,                            \
		     "an event channel has more than two subscribers")

/**
 * @brief Compile-time check of the channel assignments of all enabled nodes
 *
 * Fails the build if a channel has more than one publisher or more than two
 * subscribers. Drivers invoke it once at file scope.
 */
#define MSPM0_EVENT_DT_CHECK_CHANNELS()                                                            \
	LISTIFY(MSPM0_EVENT_NUM_CHANNELS, Z_MSPM0_EVENT_CHECK_CHAN, (;), _)

/** FPUB_x/FSUB_x CHANID field */
#define MSPM0_EVENT_CHANID_MASK 0xFFU

/**
 * @brief Connect a publisher port to a generic route channel
 *
 * @param fpub Address of the peripheral's FPUB_x register.
 * @param chan Channel number published on.
 */
static inline void mspm0_event_publish(mem_addr_t fpub, uint8_t chan)
{
	sys_write32(chan & MSPM0_EVENT_CHANID_MASK, fpub);
}

/**
 * @brief Connect a subscriber port to a generic route channel
 *
 * @param fsub Address of the peripheral's FSUB_x register.
 * @param chan Channel number listened on.
 */
static inline void mspm0_event_subscribe(mem_addr_t fsub, uint8_t chan)
{
	sys_write32(chan & MSPM0_EVENT_CHANID_MASK, fsub);
}

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_MISC_MSPM0_EVENT_MSPM0_EVENT_H_ */
