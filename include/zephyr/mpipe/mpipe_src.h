/*
 * Copyright 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Source: an element that produces buffers.
 * @ingroup mpipe_src
 */

#ifndef ZEPHYR_INCLUDE_MPIPE_MPIPE_SRC_H_
#define ZEPHYR_INCLUDE_MPIPE_MPIPE_SRC_H_

/**
 * @defgroup mpipe_src Sources
 * @ingroup mpipe_framework
 * @brief Elements that produce buffers, and drive the negotiation.
 *
 * A source has one source pad and no sink pad: it is where data enters the
 * graph, whether from a device, a file, or nothing at all. It owns the buffer
 * pool the buffers it pushes come from.
 *
 * A source carries a second responsibility the other bases do not. Because it
 * sits at the head of the graph, it is the source that **drives negotiation**
 * on the READY to PAUSED transition. It offers the capabilities it supports
 * downstream one at a time, keeps the first the whole chain accepts, reduces it
 * to a single format and announces it as an event; then it runs the buffer pool
 * query, configures and starts its pool, and sends the buffer pool event that
 * starts the pools of the elements downstream. A derived source supplies the
 * pieces - what it supports, what to do when a format is chosen, what buffers
 * it needs - and the base performs the walk.
 *
 * The pipeline takes each buffer from the pool of the source and pushes it. A
 * source produces its data in one of two ways: its pool gives buffers that
 * already hold data, as a capture device does, or its pool gives free buffers
 * and the @c fill hook puts the data in them, as a source that reads a file
 * does.
 *
 * The @c num_buffers property bounds how many buffers are produced before the
 * source declares the end of the stream; 0 means it runs until it is stopped.
 *
 * @{
 */

#include <zephyr/mpipe/mpipe_buffer.h>
#include <zephyr/mpipe/mpipe_element.h>
#include <zephyr/mpipe/mpipe_pad.h>

/**
 * @brief Properties for a base source element
 *
 * Enumeration of properties that can be configured for base source
 */
enum mpipe_prop_src {
	/** Number of buffers that the source outputs before sending EOS (uint32_t, by value) */
	MPIPE_PROP_SRC_NUM_BUFS,
	/** Last source property marker (for validation/iteration) */
	MPIPE_PROP_SRC_LAST,
};

/**
 * @brief Base source element structure
 *
 * The source element is responsible for generating data and pushing it downstream.
 * It contains a source pad for output.
 */
struct mpipe_src {
	/** Base element structure */
	struct mpipe_element element;
	/** Source pad for output data */
	struct mpipe_pad src_pad;
	/** Buffer pool for managing output buffers */
	struct mpipe_buffer_pool *pool;
	/**
	 * Number of buffers that the source outputs before sending EOS;
	 * 0 means will run forever
	 */
	uint32_t num_buffers;
	/** Apply the negotiated capability to the source pad */
	int (*set_caps)(struct mpipe_src *self, const struct mpipe_structure *caps);
	/**
	 * Decide the buffer pool for the downstream peer.
	 * The answer of downstream is the query's pool_cfg, and with it an
	 * offered pool when the query's pool pointer is set. A source with a
	 * @c fill hook may take its buffers from the offered pool: it gives it
	 * the count with mpipe_buffer_pool_adopt() and points @c pool at it,
	 * on every negotiation. An element deciding for its own pool rebuilds
	 * its config baseline here on every negotiation.
	 */
	int (*decide_buffer_pool)(struct mpipe_src *self, struct mpipe_dispatch *query);
	/**
	 * Put the next data of the stream in a free buffer of the pool.
	 * Optional: a source whose pool gives buffers that already hold data
	 * leaves it NULL. With it, the pool of the source only has to give free
	 * buffers, so it can be a pool another element offered.
	 *
	 * The hook sets the used size of the buffer, and may set its timestamp.
	 * It returns 0 when the buffer is to be pushed, -EAGAIN when there is no
	 * data this time, -ENODATA at the end of the stream, -EPIPE when the
	 * source is being stopped, and another negative errno on an error. The
	 * caller releases the buffer in every case but the first.
	 */
	int (*fill)(struct mpipe_src *self, struct net_buf *buf);
};

/**
 * @brief Initialize a source element
 *
 * This function initializes the base source element structure, including
 * the source pad and default callbacks. A concrete source calls it first from
 * its own init, with the same id, and then overrides what it needs.
 *
 * @param src Pointer to the @ref mpipe_src to initialize.
 * @param id  Unique element identifier.
 *
 * @return 0 on success, negative errno otherwise.
 */
int mpipe_src_init(struct mpipe_src *src, uint8_t id);

/**
 * @brief Change state function for base source element
 *
 * On the PAUSED to READY transition this resets the negotiated pad caps back to
 * ANY so a subsequent re-negotiation starts fresh.
 * Derived sources that override change_state must chain to this base function to
 * inherit that behavior.
 *
 * @param self Pointer to the @ref mpipe_element struct
 * @param transition Transition state, see @ref mpipe_state_change
 *
 * @return 0 on success, negative errno otherwise
 */
int mpipe_src_change_state(struct mpipe_element *self, enum mpipe_state_change transition);

/**
 * @brief Set property on source element
 *
 * @param obj Pointer to the @ref mpipe_object (source element)
 * @param key Property key identifier
 * @param val Pointer to the property value to set
 *
 * @return 0 on success, negative errno on failure
 */
int mpipe_src_set_property(struct mpipe_object *obj, uint32_t key, const void *val);

/**
 * @brief Get property from source element
 *
 * @param obj Pointer to the @ref mpipe_object (source element)
 * @param key Property key identifier
 * @param[out] val Pointer to store the retrieved property value
 *
 * @return 0 on success, negative errno on failure
 */
int mpipe_src_get_property(struct mpipe_object *obj, uint32_t key, void *val);

/** @} */

#endif /* ZEPHYR_INCLUDE_MPIPE_MPIPE_SRC_H_ */
