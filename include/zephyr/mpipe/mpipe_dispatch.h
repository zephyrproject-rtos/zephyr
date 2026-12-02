/*
 * Copyright 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Queries and events exchanged between elements
 * @ingroup mpipe_dispatch
 */

#ifndef ZEPHYR_INCLUDE_MPIPE_MPIPE_DISPATCH_H_
#define ZEPHYR_INCLUDE_MPIPE_MPIPE_DISPATCH_H_

/**
 * @defgroup mpipe_dispatch Dispatches
 * @ingroup mpipe_framework
 * @brief Queries and events exchanged between elements.
 *
 * A dispatch is what an element hands its peer across a pad link when what
 * it sends is not data. It is one of two things:
 *
 * - a **query**, passed to mpipe_pad_query(): the peer answers it in place,
 *   so the asker reads the answer back out of the dispatch;
 * - an **event**, passed to mpipe_pad_send_event(): a one-way announcement
 *   the peer acts on and forwards.
 *
 * One fixed-size structure carries both, because a negotiation must allocate
 * nothing. A dispatch is not an @ref mpipe_message either: a message travels
 * up the bus to the application, a dispatch travels across a pad link between
 * two elements.
 *
 * Nothing in the structure says which of the two it is. The type says what
 * the dispatch is about, and the function it is passed to decides whether it
 * asks or announces:
 *
 * | Type | As a query | As an event |
 * | :--- | :--- | :--- |
 * | CAPS | what do you accept, given this filter? | this is the format, apply it |
 * | BUFFER_POOL | what buffers do you need? | the pools are settled, start yours |
 * | EOS | - | the stream is over |
 * | FLUSH_START | - | the pipeline is stopping: free what you hold |
 *
 * The buffer pools are settled like the format, in two passes. The query
 * collects what every element needs and starts nothing, because a pool that an
 * element adopts and offers on upstream still receives demands until the query
 * is back at the source. The source then sends MPIPE_DISPATCH_BUFFER_POOL as
 * an event, and each element starts its pools when the event reaches it:
 *
 * - a transform or a parser starts its output pool, its own or one it adopted;
 * - an element that offered a pool nobody adopted starts it for itself, see
 *   mpipe_buffer_pool_start_unadopted();
 * - every element forwards the event downstream, a tee to all its branches.
 *
 * A pool that fails to start fails the event, and with it the change of the
 * pipeline from READY to PAUSED.
 *
 * A pipeline sends MPIPE_DISPATCH_FLUSH_START from the pad of its source when
 * it goes from PAUSED to READY, before it joins its thread. That thread may be
 * blocked inside an element, for example in acquire_buffer() of a pool whose
 * buffers are all held by a queue. The event asks every element to let the
 * thread go:
 *
 * - a queue frees the buffers it holds and accepts no more;
 * - every other element forwards the event downstream.
 *
 * The event is sent from the thread that changes the state, while the pipeline
 * thread may still be inside the process function of the element. A handler
 * must therefore not free or reconfigure anything that the process function
 * uses. The element does that in its own change from PAUSED to READY, which
 * the pipeline runs after it has joined its thread.
 * @{
 */

#include <zephyr/mpipe/mpipe_buffer.h>
#include <zephyr/mpipe/mpipe_structure.h>

/**
 * @brief Supported dispatch types.
 */
enum mpipe_dispatch_type {
	MPIPE_DISPATCH_UNKNOWN = 0,     /**< Uninitialized dispatch */
	MPIPE_DISPATCH_EOS,             /**< End of stream, an event */
	MPIPE_DISPATCH_CAPS,            /**< Capability, a query or an event */
	MPIPE_DISPATCH_BUFFER_POOL,     /**< Buffer pool, a query or an event */
	MPIPE_DISPATCH_FLUSH_START,     /**< The pipeline is stopping, an event */
	MPIPE_DISPATCH_END = UINT8_MAX, /**< Maximum dispatch type identifier */
};

/**
 * @brief A query or an event traveling a pad link.
 *
 * A dispatch travels a synchronous walk, so it references storage that
 * outlives the walk instead of embedding a copy of everything it carries.
 * It is declared with a designated initializer and has no init function -
 * zero is the neutral value of every field:
 *
 * @code
 * struct mpipe_dispatch query = {
 *         .type = MPIPE_DISPATCH_CAPS,
 *         .caps = &caps_storage,
 * };
 * @endcode
 */
struct mpipe_dispatch {
	/** Dispatch type from @ref mpipe_dispatch_type */
	uint8_t type;
	/**
	 * The capability carried, or NULL when the dispatch carries none.
	 *
	 * The creator points this at storage it owns for the whole walk; every
	 * other element reads through it and answers by copying into it, never
	 * by repointing it.
	 *
	 * | Value | On a query (in/out storage) | On an event (an announcement) |
	 * | :--- | :--- | :--- |
	 * | a capability | the filter to answer within | the format decided on |
	 * | ANY | no constraint: answer with all you support | never send one |
	 * | NULL | caller error: nowhere to answer | nothing to announce |
	 *
	 * A query function may dereference this without checking: a caps query
	 * carrying no storage is refused by mpipe_pad_query() with -EINVAL
	 * before any of them is called. An event handler must check, since NULL
	 * is a valid thing for an event to carry.
	 *
	 * A caps event carrying none is a trigger rather than an
	 * announcement: a source that knows no format (a file source) still
	 * sends one, and the first element that does know one puts it in and
	 * announces it downstream.
	 */
	struct mpipe_structure *caps;
	/** Buffer pool its proposer makes available (not owned) */
	struct mpipe_buffer_pool *pool;
	/** A pool config proposed without a pool, negotiated by value */
	struct mpipe_buffer_pool_config pool_cfg;
};

/** @} */

#endif /* ZEPHYR_INCLUDE_MPIPE_MPIPE_DISPATCH_H_ */
