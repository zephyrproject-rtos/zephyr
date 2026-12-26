/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Main header file for the server side of the RPC channels.
 */

#ifndef ZEPHYR_INCLUDE_MPIPE_UTILS_MPIPE_RPC_SERVER_H_
#define ZEPHYR_INCLUDE_MPIPE_UTILS_MPIPE_RPC_SERVER_H_

/**
 * @defgroup mpipe_rpc_server RPC server
 * @ingroup mpipe
 * @brief Answer the calls of client elements with pipeline servers.
 *
 * A client element calls its server through an @ref mpipe_rpc_channel. This is
 * the other end: it receives the calls every client element makes, whatever
 * it carries, and answers them with a @ref mpipe_pipeline_server. It knows no
 * transport. An RPC backend receives the calls from the other core and passes
 * them on, so a backend holds the wire format and nothing of what a call does.
 *
 * One RPC server answers the client elements that share one connection of the
 * backend. Each of them opens one of the pipeline servers, by its number, and
 * names the instance it got in every later call. A pipeline server is opened
 * by one client element only.
 *
 * What depends on the kind of data, the formats above all, is answered by the
 * adapter of each plugin, which takes the pipeline server of the instance from
 * mpipe_rpc_server_get_pipeline().
 *
 * As a pipeline server, an RPC server is not reentrant: all its calls come
 * from one thread.
 *
 * @{
 */

#include <stdint.h>

#include <zephyr/kernel.h>

#include <zephyr/mpipe/mpipe_element.h>
#include <zephyr/mpipe/utils/mpipe_pipeline_server.h>

/** Largest number of pipeline servers of one RPC server */
#define MPIPE_RPC_SERVER_MAX_PIPELINES 32U

/**
 * @brief RPC server
 */
struct mpipe_rpc_server {
	/** The pipeline servers, one per function a client element can open */
	struct mpipe_pipeline_server *const *pipelines;
	/** Number of pipeline servers */
	uint32_t num_pipelines;
	/** One bit per pipeline server that a client element has opened */
	uint32_t opened;
	/** How long a pipeline with a source of its own is waited for its next buffer */
	k_timeout_t produce_timeout;
};

/**
 * @brief Initialize an RPC server
 *
 * @param server Server to initialize.
 * @param pipelines The pipeline servers, which must remain valid. A client
 *                  element opens function @c n to reach @p pipelines[n].
 * @param num_pipelines Number of pipeline servers, at most
 *                      @ref MPIPE_RPC_SERVER_MAX_PIPELINES.
 * @param produce_timeout How long mpipe_rpc_server_process() waits for the
 *                        next buffer of a pipeline that has a source of its
 *                        own. The other calls of the server wait during that
 *                        time, a stop included.
 */
void mpipe_rpc_server_init(struct mpipe_rpc_server *server,
			   struct mpipe_pipeline_server *const *pipelines, uint32_t num_pipelines,
			   k_timeout_t produce_timeout);

/**
 * @brief Open a pipeline server for a client element
 *
 * @param server The server.
 * @param function Number of the pipeline server.
 * @param[out] instance What the client element names in every later call.
 *
 * @retval 0 Success.
 * @retval -ENOENT The server has no such function
 * @retval -EBUSY Another client element has opened this function
 */
int mpipe_rpc_server_open(struct mpipe_rpc_server *server, uint32_t function, uint32_t *instance);

/**
 * @brief Get the pipeline server of an instance
 *
 * For the adapter of a plugin, whose calls carry the instance too.
 *
 * @param server The server.
 * @param instance Instance a client element opened.
 *
 * @return The pipeline server, NULL when no client element opened @p instance.
 */
struct mpipe_pipeline_server *mpipe_rpc_server_get_pipeline(struct mpipe_rpc_server *server,
							    uint32_t instance);

/**
 * @brief Process one buffer of a client element
 *
 * The buffers a client gives say what it is: a transform gives both, a sink
 * the input only, and a source the output only, which the pipeline then fills
 * with its next buffer.
 *
 * @param server The server.
 * @param instance Instance the client element opened.
 * @param in_buf Address of the input buffer, 0 when the client is a source.
 * @param in_sz Number of valid bytes in the input buffer.
 * @param out_buf Address of the output buffer, 0 when the client is a sink.
 * @param out_cap Size of the output buffer in bytes.
 * @param[out] out_sz Number of bytes written to the output buffer, 0 when the
 *                    pipeline produced nothing. May be NULL when the client
 *                    is a sink.
 *
 * @retval 0 Success.
 * @retval -EINVAL No client element opened @p instance
 * @retval -EAGAIN For a source, no buffer came within the time the server waits
 * @retval -ENODATA For a source, the stream of the pipeline ended
 * @return Another negative errno of mpipe_pipeline_server_process() or
 *         mpipe_pipeline_server_produce()
 */
int mpipe_rpc_server_process(struct mpipe_rpc_server *server, uint32_t instance, uintptr_t in_buf,
			     uint32_t in_sz, uintptr_t out_buf, uint32_t out_cap, uint32_t *out_sz);

/**
 * @brief Take the pipeline of a client element through a state transition
 *
 * @param server The server.
 * @param instance Instance the client element opened.
 * @param transition The transition the client element goes through.
 *
 * @retval 0 Success.
 * @retval -EINVAL No client element opened @p instance
 * @return Another negative errno of mpipe_pipeline_server_set_state()
 */
int mpipe_rpc_server_set_state(struct mpipe_rpc_server *server, uint32_t instance,
			       enum mpipe_state_change transition);

/**
 * @brief End the stream of the pipeline of a client element
 *
 * @param server The server.
 * @param instance Instance the client element opened.
 *
 * @retval 0 Success.
 * @retval -EINVAL No client element opened @p instance
 * @return Another negative errno of mpipe_pipeline_server_eos()
 */
int mpipe_rpc_server_eos(struct mpipe_rpc_server *server, uint32_t instance);

/** @} */

#endif /* ZEPHYR_INCLUDE_MPIPE_UTILS_MPIPE_RPC_SERVER_H_ */
