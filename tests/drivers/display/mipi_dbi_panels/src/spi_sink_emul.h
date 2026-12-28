/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef SPI_SINK_EMUL_H_
#define SPI_SINK_EMUL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/spi_emul.h>

/*
 * SPI emulator standing in for the panel behind a zephyr,mipi-dbi-spi host:
 * it accepts every transfer, answers reads with zeros, counts the traffic,
 * and can be made to fail all transfers.
 */
struct spi_sink {
	struct spi_emul link;
	uint32_t transfers;
	size_t tx_bytes;
	bool fail;
};

#define SPI_SINK_IS_PANEL_OF(emul_node_id, node_id)                                                \
	DT_SAME_NODE(DT_PHANDLE(emul_node_id, panel), node_id) ||

/** Whether an emulated MIPI DBI panel takes the place of the sink of a panel node. */
#define SPI_SINK_REPLACED(node_id)                                                                 \
	(DT_FOREACH_STATUS_OKAY_VARGS(zephyr_mipi_dbi_panel_emul, SPI_SINK_IS_PANEL_OF, node_id)   \
	 false)

/**
 * The SPI sink emulator of a panel node, or NULL if its host is not a SPI one
 * or if the sink is replaced.
 */
#define SPI_SINK_EMUL_GET(node_id)                                                                 \
	COND_CODE_1(DT_NODE_HAS_COMPAT(DT_PARENT(node_id), zephyr_mipi_dbi_spi),                   \
		    (SPI_SINK_REPLACED(node_id) ? NULL : EMUL_DT_GET(node_id)), (NULL))

static inline struct spi_sink *spi_sink_get(const struct emul *emul)
{
	return (emul != NULL) ? emul->data : NULL;
}

#endif /* SPI_SINK_EMUL_H_ */
