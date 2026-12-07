/*
 * Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_NET_MCP_MCP_SERVER_HTTP_H_
#define ZEPHYR_INCLUDE_NET_MCP_MCP_SERVER_HTTP_H_

/**
 * @file
 * @brief Model Context Protocol (MCP) Server HTTP API
 * @addtogroup mcp_server
 */

#include <zephyr/kernel.h>
#include <zephyr/net/mcp/mcp_server.h>

/**
 * @brief Initialize the HTTP Server
 *
 * @param server_ctx Server context handle
 *
 * @retval 0 Success, or the transport is already initialized for this server
 * @retval -EALREADY The transport is already initialized for another server
 * @retval -errno Other failure
 */
int mcp_server_http_init(mcp_server_ctx_t server_ctx);

/**
 * @brief Start the HTTP Server
 *
 * @param server_ctx Server context handle
 * @return 0 on success, negative errno on failure
 */
int mcp_server_http_start(mcp_server_ctx_t server_ctx);

#endif /* ZEPHYR_INCLUDE_NET_MCP_MCP_SERVER_HTTP_H_ */
