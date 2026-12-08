/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host side of the SX127x emulator air medium for native_sim: one UDP socket per process on
 * the loopback interface. Built in the runner context, with the host C library.
 */

#undef _XOPEN_SOURCE
/* Note: This is used only for interaction with the host C library, and is therefore exempt of
 * coding guidelines rule A.4&5 which applies to the embedded code using embedded libraries
 */
#define _XOPEN_SOURCE 600

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <nsi_tasks.h>
#include <nsi_tracing.h>

#include "sx127x_air_native_bottom.h"

static int air_fd = -1;
static uint32_t air_id;
static uint32_t air_nodes;
static uint32_t air_base_port;

static void air_addr(struct sockaddr_in *addr, uint32_t id)
{
	memset(addr, 0, sizeof(*addr));
	addr->sin_family = AF_INET;
	addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr->sin_port = htons((uint16_t)(air_base_port + id));
}

void sx127x_air_bottom_open(uint32_t id, uint32_t nodes, uint32_t base_port)
{
	struct sockaddr_in addr;
	int fd;

	air_id = id;
	air_nodes = nodes;
	air_base_port = base_port;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		nsi_print_error_and_exit("sx127x air: socket() failed: %s\n", strerror(errno));
	}

	air_fd = fd;
	air_addr(&addr, id);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		nsi_print_error_and_exit("sx127x air: bind() to UDP port %u failed: %s\n",
					 base_port + id, strerror(errno));
	}
}

static void sx127x_air_bottom_close(void)
{
	if (air_fd >= 0) {
		(void)close(air_fd);
		air_fd = -1;
	}
}

NSI_TASK(sx127x_air_bottom_close, ON_EXIT_PRE, 100);

void sx127x_air_bottom_send(const void *buf, size_t len)
{
	struct sockaddr_in addr;

	if (air_fd < 0) {
		return;
	}

	for (uint32_t id = 0U; id < air_nodes; id++) {
		if (id == air_id) {
			continue;
		}

		air_addr(&addr, id);
		/* A peer that is not running yet simply misses the transmission */
		(void)sendto(air_fd, buf, len, 0, (struct sockaddr *)&addr, sizeof(addr));
	}
}

size_t sx127x_air_bottom_recv(void *buf, size_t size)
{
	ssize_t ret;

	if (air_fd < 0) {
		return 0U;
	}

	ret = recv(air_fd, buf, size, 0);
	if (ret < 0) {
		if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR &&
		    errno != ECONNREFUSED) {
			nsi_print_warning("sx127x air: recv() failed: %s\n", strerror(errno));
		}
		return 0U;
	}

	return (size_t)ret;
}
