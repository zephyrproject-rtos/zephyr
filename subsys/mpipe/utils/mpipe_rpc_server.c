/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <zephyr/mpipe/utils/mpipe_rpc_server.h>

void mpipe_rpc_server_init(struct mpipe_rpc_server *server,
			   struct mpipe_pipeline_server *const *pipelines, uint32_t num_pipelines,
			   k_timeout_t produce_timeout)
{
	__ASSERT_NO_MSG(server != NULL);
	__ASSERT_NO_MSG(pipelines != NULL);
	__ASSERT_NO_MSG(num_pipelines > 0U && num_pipelines <= MPIPE_RPC_SERVER_MAX_PIPELINES);

	server->pipelines = pipelines;
	server->num_pipelines = num_pipelines;
	server->opened = 0U;
	server->produce_timeout = produce_timeout;
}

/* Function n is pipeline server n, and so is the instance */
int mpipe_rpc_server_open(struct mpipe_rpc_server *server, uint32_t function, uint32_t *instance)
{
	__ASSERT_NO_MSG(server != NULL);
	__ASSERT_NO_MSG(instance != NULL);

	if (function >= server->num_pipelines || server->pipelines[function] == NULL) {
		return -ENOENT;
	}

	/* Two client elements on one pipeline would mix their buffers and their states */
	if ((server->opened & BIT(function)) != 0U) {
		return -EBUSY;
	}

	server->opened |= BIT(function);
	*instance = function;

	return 0;
}

struct mpipe_pipeline_server *mpipe_rpc_server_get_pipeline(struct mpipe_rpc_server *server,
							    uint32_t instance)
{
	__ASSERT_NO_MSG(server != NULL);

	if (instance >= server->num_pipelines || (server->opened & BIT(instance)) == 0U) {
		return NULL;
	}

	return server->pipelines[instance];
}

int mpipe_rpc_server_process(struct mpipe_rpc_server *server, uint32_t instance, uintptr_t in_buf,
			     uint32_t in_sz, uintptr_t out_buf, uint32_t out_cap, uint32_t *out_sz)
{
	struct mpipe_pipeline_server *pipeline = mpipe_rpc_server_get_pipeline(server, instance);

	if (out_sz != NULL) {
		*out_sz = 0U;
	}

	if (pipeline == NULL) {
		return -EINVAL;
	}

	/* A source client gives no input buffer: it takes what the pipeline produces */
	if (in_buf == 0U) {
		return mpipe_pipeline_server_produce(pipeline, (void *)out_buf, out_cap, out_sz,
						     server->produce_timeout);
	}

	/* A sink client gives no output buffer */
	if (out_buf == 0U) {
		return mpipe_pipeline_server_process(pipeline, (void *)in_buf, in_sz, NULL, 0U,
						     NULL);
	}

	return mpipe_pipeline_server_process(pipeline, (void *)in_buf, in_sz, (void *)out_buf,
					     out_cap, out_sz);
}

int mpipe_rpc_server_set_state(struct mpipe_rpc_server *server, uint32_t instance,
			       enum mpipe_state_change transition)
{
	struct mpipe_pipeline_server *pipeline = mpipe_rpc_server_get_pipeline(server, instance);

	if (pipeline == NULL) {
		return -EINVAL;
	}

	return mpipe_pipeline_server_set_state(pipeline, MPIPE_STATE_TRANSITION_NEXT(transition));
}

int mpipe_rpc_server_eos(struct mpipe_rpc_server *server, uint32_t instance)
{
	struct mpipe_pipeline_server *pipeline = mpipe_rpc_server_get_pipeline(server, instance);

	if (pipeline == NULL) {
		return -EINVAL;
	}

	return mpipe_pipeline_server_eos(pipeline);
}
